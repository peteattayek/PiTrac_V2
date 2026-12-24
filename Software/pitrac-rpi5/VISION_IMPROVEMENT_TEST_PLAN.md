<!-- SPDX-License-Identifier: GPL-2.0-only -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Board v4 (Dual-Mira220 Stereo) Vision, Launch-Angle & Spin Improvement Test Plan (Rev 8 — Frozen Capture Stack)

**Purpose:** Self-contained technical analysis, dataset collection protocol, and prioritized A/B
experiment plan for improving ball detection, stereo launch-angle/speed metrology, and 3D spin
estimation on **PiTrac V2 Board v4** (Raspberry Pi 5 + dual ams OSRAM Mira220 global-shutter
850 nm cameras), both **with the current closed-source NCNN models** and **with open/classical
alternatives**.

**Guiding Principle (Rev 8 — Code Frozen, Measure First):** *Freeze the Rev 7 capture stack as-is.
Get ONE reproducible real-model Pi 5 replay baseline on existing or pilot live shots first, then
make ONE data-driven keep-or-drop optimization (`C1-pregate` ONLY or `A1a` ONLY) before building
any heavier tooling. Static-flash admission, `1B-dyn` spin truth, and `1E` commercial reference LM
are **per-experiment prerequisites** for later accuracy claims — NOT blockers for Milestone 1.*

> **Current live status (`2026-12-24`):** See [§9](#9-empirical-decision-log--current-status-rev-10--2026-12-24) — **`SW v1.87` Unified Zero-ML Vision Pipeline** (`ZERO_ML_RELIEF_STEREO` default, opt-in `--spin-backend spincnn`, `dataset_midb200_187_roi1000_v1`) is deployed live on `pitrac2` alongside **Board 5 FW `1.86`** (`mode=short`, `119.8 fps`, `outdoor_hold_us=120`, `outdoor_max_hold0_us=1500`).

---

## 1. System Context, Licensing & Constraints

### 1.1 Hardware & Optical Configuration (Board v4 / Board 5 Verified Baseline)
- **Host:** Raspberry Pi 5 (ARM64 Cortex-A76, 4 cores, native `FEAT_FP16`, Debian 13 Trixie).
- **Cameras:** Dual monochrome **ams OSRAM Mira220** global-shutter sensors, `1600×1400` (`8:7`,
  `2.79 µm` pixel pitch), fixed **`1×` hardware analog gain**, native V4L2/RP1-CFE capture
  (`Y8_1X8` / `Y12_1X12` packed 12-bit `Y12P`), hardware slave-triggered via RP2354B Board v4
  through individual `TXS0108E` 1.8 V level shifters (`4–16 ns` verified inter-camera skew).
- **Optics & Illumination:** 850 nm band-pass filters + high-current 850 nm pulsed LED strobe
  (`~9 A × 9–15 µs` motion-frozen multi-flash bursts, aperiodic pulse schedules via Protocol 5).
- **Calibrated Stereo Rig (2026-12-07 validated on Board 5, `0°` rig):**
  - Focus distance: `~360 mm` (flight plane `d ≈ 426 mm`); actual calibrated **`fx ≈ 1234–1237 px`, `fy ≈ 1237–1242 px`** (`CAM0` lower/level `11-0054`, `CAM1` upper tilted `~21.9°` `10-0054`).
  - Vertical stereo baseline: `234.1 mm` (`t_10 ≈ [0.001, 0.217, 0.089] m`); stereo holdout `0.146 px`;
    Sampson RMS `0.205 px`; world 3D RMS `0.120 mm` (`max 0.358 mm`).
  - Mono holdout: `CAM0 0.274 px`, `CAM1 0.298 px`.
- **Safety & Scope Rules (Non-Negotiable):**
  - Pi 5 powered via J8 (`SW2` taped over, Pi USB-C unplugged), `GPIO27 PULSE_LIMIT_DISABLE = 0`,
    beam duty `≤ 25 %`, never raise a live-strobe hardware/firmware limit to make a test pass.
  - Keep `Hardware/firmware/` untouched on this Pi-software integration branch.
- **Hard-Won Empirical Constraints (Do Not Re-Litigate):**
  1. **Keep `v4_ball_refiner.cpp` strict gates (`0.70 px` RMS / `0.52` inlier frac) unchanged:**
     Vertical strobe Lambertian crescent shading pulls relaxed fits `3–7 px` vertically and worsens
     stereo Sampson error `2.4×–4.5×` on real shots (YOLO26 already reaches `0.40–0.47 px` Sampson).
     *Re-confirmed 2026-12-17 on 11 `FW 1.79 / RAW12` airborne shots (`q1–q21`)*: relaxing to
     `1.00 / 0.40` or `1.15 / 0.35` worsened 3D ballistic RMS on **9–10 of 11 shots** (`+0.437 mm`
     and `+0.546 mm` mean delta; e.g., `q5` `0.210 → 1.480 mm`, `q6` `0.429 → 1.649 mm`).
  2. **Do NOT alter Stage-1 `SpinPredictor` NCNN inputs (`in0`/`in1`) with glare-isolated normalized convolution:**
     Shifts input distribution away from pretrained NCNN weights (`Dec9_q7` match dropped
     `0.513 → 0.328`). Keep `MakeSurfaceInput` matched to training for Stage-1 NCNN `in0`/`in1`
     ONLY; decouple all classical spherical ZNCC stages (`RefineRotation`, `SearchRotationWide`,
     `EvaluateCandidateWideUniqueness`, `ScoreRotationsAtMidpointBatch`) onto
     `MakeSurfaceInputNormalized` (`kGlareLevel = 1.35`, `5×5` ellipse dilation, normalized-convolution
     DoG over `valid_native`, raising usable ball coverage from `43%–59%` to `92%–98%` with zero
     stationary outer limb ring or 3-LED specular moat).
  3. **3D spin frame math (`v2_spin_estimator.cpp`) is already validated `< 1%` across cameras:**
     On `Dec9_q7 P(1→2)` (`130–159 DN`), `CAM0` (`3,580 RPM`) and `CAM1` (`3,546 RPM`) agreed to
     `34 RPM`. `Dec10_q1/q2` missed spin due to dim `47–55 DN` crops at `gain = 4` + chrome
     clubhead overlap (addressed by `shot_analogue_gain = 8` and optional `12°` rigid pod yaw).
  4. **Watch `blur_px` on `gain = 8`:** `max_blur_px = 6.0` initially gave `12/12` separation (`10 µs`:
     `2.50–5.88 px`; `35 µs`: `6.16–9.09 px`), with `Dec10_q2 CAM0` brushing `5.88 px`. In `cc5f844`,
     `SpinGateConfig::max_blur_px` is raised to **`10.0 px`** (deployed and live-tested on Board 5)
     while keeping the widened radial search plateau in `v4_ball_refiner.cpp`.

### 1.2 Proprietary Model Boundary & Explicit Permission Scope ([`LICENSE.MODEL.md`](LICENSE.MODEL.md))
- **Closed / Proprietary:** `yolo26-ball-detector` (`best.ncnn.param`/`.bin`) and `spin-predictor`
  (`best.ncnn.param`/`.bin`) weights, graph definitions, and training materials are governed by
  `LICENSE.MODEL.md` v1.1 (trained on a **single IMX296 `1456×1088` `3.45 µm` 4:3 camera via
  `libcamera` ISP**).
- **Benchmarking Permission:** The repository owner holds **explicit prior written permission** to
  benchmark and compare against the current proprietary models.
- **Clean-Room Rule for Any Open Replacement (A4 / C5 / C6):** Even with benchmarking permission,
  any open-weights model trained as a replacement (e.g., C6) **must NOT** be distilled from or
  pseudo-labeled using proprietary `YOLO26` or `SpinPredictor` outputs. Use **only** synthetic 3D
  renders and independently measured ground truth (encoder/protractor, manual dot/ball labels, or
  commercial reference LM).
- **Open Source (`GPL-2.0-only`):** All C++ inference wrappers, preprocessing, refinement,
  triangulation, pulse matching, and spin-geometry modules in
  [`Software/LMSourceCode/ImageProcessing/`](Software/LMSourceCode/ImageProcessing/):
  - [`v4l2_mira220_backend.cpp`](Software/LMSourceCode/ImageProcessing/v4l2_mira220_backend.cpp) — V4L2/CFE capture, `UnpackRaw12PToScaledGrey8`, opt-in `RepackRaw12PToTight`
  - [`ncnn_detector.cpp`](Software/LMSourceCode/ImageProcessing/ncnn_detector.cpp) — YOLO26 NCNN letterbox (`736×544`), inference, NMS *(note: mutates per-instance buffers — not thread-safe on one shared instance!)*
  - [`v4_ball_refiner.cpp`](Software/LMSourceCode/ImageProcessing/v4_ball_refiner.cpp) — 64-ray radial bright-limb circle refiner, neighbor exclusion, `blur_px`, `texture_score`, `ExtractSquareBallCrop`
  - [`stereo_reconstructor.cpp`](Software/LMSourceCode/ImageProcessing/stereo_reconstructor.cpp) — Brown-Conrady undistortion, ideal-pixel Sampson check, linear DLT triangulation
  - [`v2_pulse_matcher.cpp`](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp) — 3D ballistic least-squares pulse matching (fixed gravity)
  - [`spin_predictor.cpp`](Software/LMSourceCode/ImageProcessing/spin_predictor.cpp) & [`spin_surface.cpp`](Software/LMSourceCode/ImageProcessing/spin_surface.cpp) — DoG surface preprocessing (`MakeSurfaceInput`), 6D NN inference + Gram-Schmidt, 2-pass ZNCC local search (`RefineRotation`)
  - [`v2_spin_estimator.cpp`](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp) — same-camera continuous-angle midpoint perspective compensation, `R_world_from_mid`, Rodrigues `log_SO3(R)/dt`, quality gates
  - [`v2_shot_pipeline.cpp`](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp) — permutation-invariant bipartite stereo assignment + Murty 2nd-best check + spin selection
  - [`v4_shot_session.cpp`](Software/LMSourceCode/ImageProcessing/v4_shot_session.cpp) & [`lm_main.cpp`](Software/LMSourceCode/ImageProcessing/lm_main.cpp) — session loop, model wiring, post-publish dataset archival & attempt ledger
  - [`v4_dataset_archive.cpp`](Software/LMSourceCode/ImageProcessing/v4_dataset_archive.cpp) — opt-in lossless `.raw12` + `.pgm` + `meta.json` + immutable `rigs/rig_<sha256_16>.json` + `attempts.jsonl`

### 1.3 Sensor-Agnostic Architecture Principles (Future-Proofing Across Camera Changes)
Every improvement in this plan is designed to remain **camera- and sensor-agnostic wherever
physically possible** so switching to another global-shutter sensor (e.g., IMX296, OV9281, AR0234,
or a successor to Mira220, monochrome or ISP-backed, 8/10/12/16-bit) requires **zero changes to
detection, metrology, or spin algorithms**:

1. **Strict Backend Isolation:** Only implementations of `ICameraCaptureBackend` know about V4L2
   media graphs, I2C slave-trigger registers, sensor-specific analog/digital gain, and packed raw
   wire formats (`Y12P`, `Y10P`, `GREY`, etc.). Everything downstream consumes generic `RawFrame`
   metadata (`width`, `height`, `bit_depth`, `is_linear`, `pedestal12` *(to be generalized to
   `pedestal` when a non-12-bit raw backend is added)*, `digital_gain`) + calibrated
   `StereoRigCalibration`.
2. **Dynamic Geometry & Aspect-Ratio Matching (No Hardcoded Resolutions):** Never hardcode
   `1600×1400`, `1456×1088`, or `1600×1184` in vision algorithms. Active ROIs (A1c) are computed
   dynamically from `(frame.width, frame.height)`, the detector's target aspect ratio
   `input_w / input_h`, and per-camera calibrated/observed hitting-zone bounds (becoming an
   automatic no-op if a future sensor already matches the detector's aspect ratio).
3. **Radiometric Normalization (`bit_depth` + `is_linear` Contract):**
   - Sub-pixel limb refinement (`RefineBallCircleSubpixel`, A2) and Stage-2 spin correlation
     (`RefineRotation`, C3) operate on **black-subtracted normalized linear float `[0, 1]`** (or
     generic `uint16`/float) with saturation defined as a fraction of full scale (e.g., `≥ 0.985`,
     never hardcoded `252 DN`), working identically across 8/10/12/16-bit sensors.
   - Gamma tone mapping (`γ = 1/2.2`) before IMX296-trained ML models is applied **only when
     `frame.is_linear == true`**, so an ISP-processed sensor passes through untouched.
   - Dark-limb validity masks (C2) threshold on **SNR relative to estimated read noise / ball
     median signal**, never a fixed DN constant.
4. **Physical / Dimensionless Thresholds Instead of Fixed Pixel Counts:**
   - Replace sensor-specific pixel constants (e.g. `kReferenceRadius = 58.0f`, fixed `6.0 px` blur)
     with physical or ball-relative quantities: `blur_ratio = blur_px / radius_px` (or physical
     smear in mm via `R_ball = 21.335 mm`), dimensionless DoG sigmas (`σ_fine = 0.021·r`,
     `σ_coarse = 0.069·r` clamped by a sensor-Nyquist floor `≥ 0.8 px`), and angular epipolar
     tolerances (`mrad` / `fx`-scaled).
5. **Intrinsic- & Physics-Driven 3D Geometry:** Silhouette correction (A3a), conditioned 3D unit-ray
   cone fitting (A3b), timing+radius stereo correspondence (B0), triangulation/trajectory fitting
   (B1/B3), pinhole ray-sphere mapping (C2), and world-frame golf-spin search (C4/C5) depend
   **solely** on calibrated intrinsics/extrinsics, `R_ball = 21.335 mm`, gravity `g`, and MCU
   timestamps — completely independent of sensor pixel pitch, resolution, or lens focal length.
6. **Self-Describing Archive Schema:** `meta.json` currently records per-frame `width`, `height`,
   `bit_depth`, `is_linear`, `raw_pixel_format`, `pedestal12`, `digital_gain`, `raw12_file`,
   `raw12_stride_bytes`, `raw12_bytes`, `grey8_file`, and immutable `rig_sha256` (whose
   `rigs/rig_<sha256_16>.json` stores `module_id`, `lens_id`, `image_size`, and full `K/dist`),
   so future sensors can be mixed cleanly into the same replay harness.

---

## 2. Diagnosis: What Does Not Translate Cleanly from Single-IMX296 to Dual-Mira220 Stereo

### 2.1 Aspect Ratio, Cropping, Resizing & Image-Path Overhead
1. **YOLO26 `736×544` Pillarboxing Waste:** IMX296 (`1456×1088`, `1.338`) fills ~99% of `736×544`
   (`1.353`) at `0.50×`. Mira220 (`1600×1400`, `1.143`) is height-limited in `NCNNDetector::Letterbox`
   to `scale = 544/1400 = 0.3886` (`2.57×` downscale), rendering `621×544` plus **`115 px` of gray
   `(114,114,114)` pillarbox bars** — wasting **15.6%** of the tensor and shrinking balls by **22%**
   in YOLO space. *(Note: cropping improves ball scale/recall but does NOT shrink the fixed
   `736×544` inference tensor or inference FLOPs.)*
2. **Avoidable Image-Path Work on Critical Path:**
   - `v4_shot_session.cpp` runs `save_images` (2× JPEG encodes + disk writes + `PostImageReady` HTTP)
     **before** detection starts.
   - *(Resolved by `A1a` `KEEP`, installed on `pitrac2`)*: `lm_main.cpp` previously converted monochrome
     `1600×1400` `CV_8UC1` → `CV_8UC3` (`GRAY2BGR`) before `NCNNDetector::Letterbox`; bit-exact `CV11`
     `NCNNDetector::DetectGray` now eliminates `GRAY2BGR` + `BGR2RGB`.
3. **SpinPredictor Double Bilinear Resize, Crop Padding Drift & 8-Bit Clipping (`6307b22` status):**
   - In `lm_main.cpp`, when `side1 != side2` (depth change between pulses), the smaller crop is
     upscaled via `INTER_LINEAR` to `max(side1, side2)` and then resized *again* to `128×128` inside
     `MakeSurfaceInput`.
   - `RefineRotation` ignores passed `radius_1`/`radius_2` and hardcodes `radius = (size / 2) / 1.05`,
     while `ExtractSquareBallCrop` rounds `half = llround(radius_px * 1.05)` to an integer.
   - `MakeSurfaceInput` scales `kFineSigma = 1.2` by `radius / 58.0`; for smaller balls
     (`r ≈ 25–35 px`), `fine_sigma` drops to `0.5–0.7 px` (passing read noise before upscaling).
   - **`6307b22` linear RAW12 upgrade (live-verified on Board 5 / `1.79`–`1.81`):**
     `lm_main.cpp` now retains `raw12_tight` whenever `shot_analogue_gain >= 2`, `RefineBallCircleSubpixel`
     evaluates saturation against true 12-bit `raw12_saturation_dn = 4080` DN on unclipped linear DN,
     `ExtractSquareBallCropLinear` feeds `CV_32FC1` gain-matched linear crops (`max(0, (raw12 - ped12) * clamp(digital_gain, 1, 16) / 16.0) + 12.0`
     without 255 cap) to `MakeSurfaceInput`, and `MakeSurfaceInput` caps extreme specular glints
     pre-Gaussian at **`kPreSpecRatio = 2.0f * ball_median`**.

### 2.2 Photometry (`Y12P` Linear Digital Gain vs. `libcamera` ISP)
1. **Tone Curve & 8-Bit Clipping:** PiTrac V1 IMX296 receives `libcamera` ISP gamma + denoise.
   Board v4 `UnpackRaw12PToScaledGrey8` applies black-subtracted **linear digital gain** (`4×–8×`).
   Linear Lambertian shading falls off faster toward the limb (`cos θ` vs. `cos^(1/2.2) θ`), and
   in 8-bit fallback mode fixed `8×` gain clips bright close balls (`>= 252 DN`, triggering
   `clipped = true` when `sat_frac > 0.15`) while underexposing far balls — motivating `6307b22`'s
   always-on 12-bit `raw12_tight` refiner (`4080` DN) and `CV_32FC1` linear spin crops (live-verified on `1.79`–`1.81`).
2. **Unmasked Dark/Shadowed Limbs:** `MakeSurfaceInput` masks bright glare (`flat > 1.15`) but
   leaves dark shadowed limbs unmasked (`valid = 1.0`); dividing near-floor shadowed pixels by
   `max(local, 1.0)` amplifies read noise into fake dimple texture.
3. **850 nm Vanishing Ink:** Many visible-light ball stamps/logos vanish at 850 nm, removing logo
   landmarks and increasing reliance on dimple shadows.

### 2.3 Close-Range Stereo Geometry, Correspondence & Spin Mechanics
1. **Off-Axis Sphere Silhouette Perspective Shift:**
   A sphere of radius $R = 21.335\text{ mm}$ at distance $d$ and off-axis angle $\alpha$ projects to
   an ellipse whose silhouette midpoint is shifted radially **outward** from the true projected 3D
   center by:
   $$\Delta u = f \tan\alpha \cdot \frac{\sin^2\beta}{\cos^2\alpha - \sin^2\beta}, \quad \sin\beta = \frac{R}{d}$$
   For the real calibrated Board 5 lenses (`fx ≈ 1234 px`) at `600 px` off-center (`tan α = 0.486`,
   `cos²α = 0.809`), that shift is **`2.62 px` at `d = 360 mm`**, **`1.87 px` at `d = 426 mm`**
   (tee plane), and **`1.35 px` at `d = 500 mm`**. Because CAM0 (lower/level) and CAM1 (upper,
   `-21.9°`) form a `234.1 mm` vertical stereo baseline viewing the ball from opposite vertical
   angles, opposite outward radial shifts create a systematic depth (`Y`) and vertical bias that
   varies across the FOV and biases **VLA, HLA, speed, and `sampson_px`**. Furthermore,
   `RefineBallCircleSubpixel` fits a 2D circle on **raw distorted** pixels.
2. **Premature Epipolar-Only Rejection in Stereo Correspondence (`v2_shot_pipeline.cpp`):**
   Murty's 2nd-best check currently rejects competing 1-to-1 epipolar assignments **before** testing
   physical ball radius consistency (`f * R_ball / r_px`) or `MatchPulsesPhysical3D` ballistic
   timing! On low-VLA shots / putts aligned with the stereo baseline, pulse timing + radius often
   unambiguously separates the true correspondence from a swapped epipolar tie.
3. **Trajectory Fitting & Velocity Definition (`v2_pulse_matcher.cpp`):**
   - On 2-pulse stereo shots, fixed-gravity velocity has **zero temporal redundancy**.
   - At `30 m/s²` drag on a fast driver, mid-chord curvature ($\frac{1}{8} a T^2$) over `10–15 ms`
     is only **`0.38–0.84 mm`** — comparable to sub-pixel noise, so **free drag/lift parameters
     must NEVER be fit on individual short shots**.
4. **Spin Pre-Gates, Caching & High-Spin Wrap / Thresholds (`cc5f844` status):**
   - `PassesSpinPreGates` (`C1-pregate` `KEEP`, `max_blur_px = 10.0`, `max_neighbor_overlap_fraction = 0.25`)
     now checks cheap O(1) gates before invoking `spin_predict_fn`; caching prepared `SurfaceInput` crops
     across adjacent pairs (`0→1`, `1→2`) remains open under `C1`.
   - **High-spin wrap & 3-tier solver (`LIVE-VERIFIED` on `MidB200` `1.80` MF-PIV / `1.81` + Option 1A):**
     `SpinPredictor::Config::z_fallback_threshold = 60.0°` previously caused `lm_main.cpp` to discard
     `≥ 10,000 RPM` candidates at `1.0 ms` before `V2SpinEstimator` saw them. `cc5f844` exposes fallback
     peaks via `extra_peaks`, widens asymmetric Z search to **`[-24, +108]°`** (mirrored for LH via
     `ComputeCameraSpinZRangeDeg`), raises **`max_c4_stereo_pairs = 2`**, and deploys the **3-tier
     `V2ShotPipeline` solver** (`Tier 1` Pass-1/Pass-2 stereo-agreed → `Tier 2` `SolveJointWorldOmegaSpin`
     scoring world $\omega_{\text{world}}$ across genuinely distinct time intervals + stereo `E2` for
     `dt >= 3.512 ms` → `Tier 3` Guard-C solo for `dt < 3.512 ms`, abstaining fail-closed when aliases stay close).
   - `RefineRotation` stops at **`1.0°` grid steps** (`167 RPM` quantization step at `dt = 1.0 ms`)
     and uses orthographic sphere projection. Note also that view-dependent glare/dark-limb masks
     change the active pixel support as $R$ changes, so a higher ZNCC `match_score` can still be a
     repeated-dimple **wrong lock**!

---

## 3. Prioritized Execution Roadmap (Lean First Milestone)

> **Status note (`2026-12-24`):** Milestone 1 and the `SW v1.87` Unified Zero-ML Vision Pipeline are **complete and deployed live on `pitrac2`**. See [§9](#9-empirical-decision-log--current-status-rev-10--2026-12-24) for active next steps (live `v1.87` indoor session, `1E` commercial reference LM side-by-side validation, and outdoor `120 µs` / `940 nm` field A/B). The original roadmap is retained below for traceability.

Execute strictly in this order — **no further capture-stack edits** before completing Milestone 1:

1. **Milestone 1 (Next Session — Live Baseline + One Data-Driven A/B):**
   - **Step 1A — Existing shots or small live-only pilot:** Locate and inspect the previously
     captured 9-iron hits on `pitrac2`; if full pulse/rig inputs aren't present, capture a small
     **5–10 shot live-only pilot** via `PITRAC_V4_DATASET_DIR` (a few clean hits, `≥ 1` hit with
     a rejected spin pair, and `1–2` empty practice swings).
   - **Step 1B — One reproducible real-model Pi 5 replay command:** Link real `NCNNDetector` +
     `SpinPredictor` + `RefineBallCircleSubpixel` + `V2ShotPipeline` on one frozen shot bundle,
     confirm parity with live production `meta.json`, log provenance (git SHA, model SHA-256s,
     `rig_sha256`, gain, pulse profile), and run repeated **warmed** passes to measure per-stage
     median/p95 timings and run-to-run variance.
   - **Step 1C — One measured keep-or-drop optimization picked by the baseline:**
     - If spin spends meaningful time on pairs later rejected by gates → test **C1-pregate ONLY**
       (move existing cheap gates before `SpinPredictor`; zero crop caching, resize, or radius
       changes yet; assert `0` predictor calls on rejected pairs and unchanged published outputs).
     - If detector preprocessing is the clearer bottleneck → test **A1a ONLY** (`LetterboxGray`;
       assert unchanged detections and timing gain exceeding run-to-run variance).
2. **Phase 1 (Remaining Low-Risk Latency & Cleanup Wins):** `A1b` (async JPEG/HTTP), remaining
   `C1` items (crop caching, remove double resize, exact post-resize radius) — each gated one at a
   time on the frozen pilot/live set.
3. **Phase 2 (Metrology, Correspondence & Scale Wins):** `B0` (timing + radius-aware top-$K$
   stereo correspondence before Murty reject), `A3a` (cheap depth-seeded silhouette correction —
   *unlock static Batch 1A here*), `A2` (radiometric normalization), `A1c` (dynamic ROI validated
   on independent full-frame holdout).
4. **Phase 3 (Higher-Complexity Solvers — ONLY if Phase 1–2 Data Justifies Them):** `A1d`,
   `A3b` (conditioned 3D cone fit), `B1`/`B3a`/`B3b`, `C2`/`C3`/`C4` (*unlock `1B-dyn` real-motion
   spin truth with measured reference uncertainty here*), plus `A4`/`C5`/`C6` zero-ML/open
   alternatives.
5. **Phase 4 (Mandatory Certification & Regression Freeze):** Batch **`1E`** commercial reference
   LM certification (mandatory for any claim of improved absolute speed, VLA, HLA, or RPM) + 30-min
   Pi 5 thermal soak (`P2`) + permanent regression tests.

*(Note: Static-flash timing characterization [Step B0], `1B-dyn`, and `1E` are **off the critical
path** until the specific experiments that require them. Also note that observed timestamp extrema
from a two-exposure sweep characterize the static setup but should not by themselves be treated as
proven optical bounds without independent optical/hardware confirmation.)*

---

## 4. Phase 0 — Capture & Real-Model Replay Gate (Before Full Data Collection)

### 4.1 Archiver Capabilities (Implemented & Unit-Tested in `v4_dataset_archive.*`)
Enabled via `PITRAC_V4_DATASET_DIR` (and optional `PITRAC_V4_DATASET_TAG`) in `pitrac-lm.service`:
```text
<PITRAC_V4_DATASET_DIR>/
  rigs/
    rig_<sha256_16>.json                      # Immutable content-addressed calibration snapshot (never overwritten!)
  attempts.jsonl                              # One RFC-8259 JSON line for EVERY non-idle join (clean OR failed!)
  20261210T201503Z_s42_q7_g3/
    cam0.raw12 / cam1.raw12                   # 3,360,000 B tight MIPI Y12P (when shot_analogue_gain >= 2)
    cam0_grey8.pgm / cam1_grey8.pgm           # 2,240,017 B lossless P5 8-bit frame fed to vision
    meta.json                                 # Bound to rig_sha256 + rig_file, full scheduled_pulses, detections, result
```
- **Capture-path, admission & lease separation (important!):**
  - `pitrac-boardd` enforces single-lease exclusivity: **`SHOT_SESSION`** (held by `pitrac-lm.service`)
    and **`SUPERVISED_CAL`** (used by `pitrac-web` + `pitrac-camd`) cannot run simultaneously.
  - Each dataset source has its own verified, fail-closed capture path:
    1. **Live Joins — Batches 1D (live hits), 1E (ref LM), 1C (beam-breaking swings):** captured via
       **`pitrac-lm.service`** (`PITRAC_V4_DATASET_DIR` + `PITRAC_V4_DATASET_TAG`). On startup,
       `WriteRigSnapshotFile` writes `<dataset_dir>/rigs/rig_<sha256_16>.json` (or **reads &
       verifies SHA-256** of any existing file — if verification or write fails, archival is
       **disabled fail-closed** so no un-bound shots are ever written!). Writes per-shot
       `cam0/1.raw12`, `cam0/1_grey8.pgm`, `meta.json` (with `rig_sha256`), and appends every
       non-idle join outcome to `attempts.jsonl`.
       *(Note: `attempts.jsonl` is a **join ledger**, NOT the full hit denominator — it can log a
       board fault with no swing and cannot observe a swing that never triggered the optical beam.
       Keep an **independent external/manual attempt log** authoritative and reconcile four buckets
       separately: `(1) clean hits`, `(2) no-trigger misses`, `(3) failed joins`, `(4) archive I/O
       failures`.)*
    2. **Static Single-Flash — Batches 1A (static 3D ball grid) & 1B-stat (indexed protractor
       rotations):** with **`pitrac-lm.service` stopped**, captured via
       **`POST /api/v2/cameras/flash-snapshot`** (`confirm_live_flash=true`, `raw12=true`,
       `digital_gain=4`, `dataset_dir="/var/lib/pitrac/shots/<dataset>"`, `dataset_tag="..."`).
       - `pitrac-web` reads **one atomic deepcopy** of `gs_config.board_v4.calibration` under
         `ConfigurationManager._lock` and validates `cam0`, `cam1`, `stereo`, and
         `is_v2_stereo_bound_to_active_mono(...)` via `v2_calibration_importer` **before** acquiring
         a board lease.
       - `pitrac-camd` measures pre-flash warmup baselines (`w0`/`w1`), selects each camera's flash
         frame by **largest mean-intensity jump over baseline**, records V4L2 `tstamp_src`
         (`V4L2_BUF_FLAG_TSTAMP_SRC_SOE`/`EOF`) + monotonic frame timestamps, checks **strictly
         overlapping exposure windows** (`|ts0 - ts1| < 0.85·exp_us`), and writes ONLY to
         **`<dataset_dir>/_staging/<subdir>/`** (`O_NOFOLLOW`, `PENDING_PULSE_VERIFY`).
       - `pitrac-web` (`v2_camera_manager.py`) ALWAYS records `pulse_window_start_ns` and
         `pulse_window_end_ns` (`CLOCK_MONOTONIC`) in `data.flash` (even on diagnostic calls), and
         loads **server-side measured optical timing bounds** strictly from root-owned
         `/etc/pitrac/flash-timing-cal.json` (or `gs_config.board_v4.session.flash_timing_calibration`)
         — **NEVER from the HTTP request body**!
         - Given measured `ts = optical_anchor + L` with $L \in [L_{\min}, L_{\max}]$, the
           **conservative guaranteed-open inner optical exposure interval** is:
           - `anchor == "exposure_end"`: `[ts - L_min - exp_ns, ts - L_max]`
           - `anchor == "exposure_start"`: `[ts - L_min, ts - L_max + exp_ns]`
         - Admission requires `common_start <= pulse_window_start_ns` AND
           `pulse_window_end_ns <= common_end` (strictly inside BOTH cameras' guaranteed-open
           intervals; unverified server calibration fails closed with `FLASH_TIMING_UNVERIFIED`).
         - It also verifies captured `cam0`/`cam1` physical `i2c_bus` & `module` match the
           calibrated witnesses, writes `rigs/rig_<sha256_16>.json` + `admission.json`, verifies
           shared-group mode **and group GID** on `dataset_dir`, `rigs/`, `admission.json`, and
           `staged_path`, and makes **`os.replace(staged_path, dest_dir)` strictly the LAST
           filesystem operation** (so no provisioning error can ever leave a published directory
           behind!).
       - **Verified shared-group permissions & GID (no ignored `chmod`):** Both
         `v4_dataset_archive.cpp` (`pitrac-cam`) and `v2_camera_manager.py` (`pitrac-web`) apply
         `02775`/`0664` on POSIX and verify effective `access()`, group-write bits, **and shared
         group GID (`pitrac-web`)** via `stat()`, failing closed with `ARCHIVE_PROVISIONING_ERROR`
         before any rename if misprovisioned.
    3. **Dark / Ambient Frames — Batch 1C (no beam break):** with `pitrac-lm.service` stopped,
       captured via dedicated **`POST /api/v2/cameras/raw12-ambient`** (`dataset_dir`, `dataset_tag`,
       `exposure_us`), which **strictly forbids `charuco_v4`** so dark frames never pollute the
       active ChArUco calibration session.
    4. **Real-Motion Spin Truth — Batch 1B-dyn:** A **stationary motorized spinner inside a single
       multi-flash exposure superimposes all rotated ball orientations onto the exact same pixels**!
       Furthermore, camera framerate alone (e.g. `1,000 fps`) is **not** a ground-truth accuracy
       spec: at `11,000 RPM` (`66°/ms`), a `0.5°` angle budget equals **`7.6 µs`** of timing
       uncertainty *before* marker-tracking error! Therefore, 1B-dyn MUST use either **(a) separately
       resolved single-flash exposures on a motorized spinner with synchronized optical encoder
       angle truth** OR **(b) an independent moving-ball reference with a measured combined
       reference-angle uncertainty at the actual flash times** (target `σ_ref ≤ 0.25°` before using
       1B-dyn to judge C2!).

### 4.2 Phase 0 Gates (Live-First for Milestone 1; Static/1B-dyn Deferred Until Needed)
1. **Sync & incremental rebuild on `pitrac2` (live staging dir `/home/pitrac2/pitrac-v4-stage/pitrac-rpi5/`):**
   ```bash
   ninja -C /home/pitrac2/pitrac-v4-stage/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/build_user -j4
   # (or full profile install via /home/pitrac2/pitrac-v4-stage/pitrac-rpi5/packaging/build.sh dev --profile=board_v4)
   ```
   Verify `/etc/systemd/system/pitrac-lm.service.d/dataset.conf` points to the target directory
   (e.g., `/var/lib/pitrac/shots/dataset_v1` for the `0°` rig; use a separate directory such as
   `dataset_yaw12_v1` if/when the `12°` rigid pod is installed).
2. **Milestone 1 Live-Only Gate (Immediate Critical Path):**
   - Inspect existing 9-iron captures on `pitrac2` or capture a small **5–10 shot live-only pilot**
     (`pitrac-lm.service` with `PITRAC_V4_DATASET_DIR`): clean hits, `≥ 1` hit with a rejected spin
     pair, and `1–2` ball-free practice swings; maintain the independent manual attempt log.
   - Run **one Pi 5 real-model Offline Replay Runner command** on the frozen pilot bundle(s):
     verify `.raw12` → bit-exact `_grey8.pgm`, verified `rig_sha256` against
     `rigs/rig_<sha256_16>.json`, exact parity with live `meta.json` `detections` and
     `pipeline_result`, and warmed per-stage latency baseline (`archive OFF` vs. `archive ON`
     `shot-to-publish` and `shot-to-ready`).
3. **Deferred Per-Experiment Capture Gates (Unlock ONLY when starting `A3a/A3b` or `C2/C5`):**
   - **Static Flash (`1A`/`1B-stat`, before `A3a`/`A3b`):** Run the two-exposure characterization
     sweep (`60 ms` + `180 ms`) + hardware/optical timing confirmation into `/etc/pitrac/flash-timing-cal.json`,
     verify real-account **live → static → live** (`pitrac-cam` ↔ `pitrac-web`) handoff with zero
     `ARCHIVE_PROVISIONING_ERROR`, confirm failed-flash zero-admission, and run static-source replay.
   - **Dark/Ambient (`1C-dark`):** `POST /api/v2/cameras/raw12-ambient` into a dedicated non-`charuco_v4`
     destination (`0` false positives on detector replay).
   - **Real-Motion Spin Truth (`1B-dyn`, before `C2`/`C5`):** Smoke-test 1 resolved-exposure
     synchronized-encoder or independently calibrated moving-ball sample with documented `σ_ref ≤ 0.25°`.

---

## 5. Dataset Collection Matrix (Development vs. Certification)

**Rule:** Treat **Batches 1A–1D as development & diagnostic evidence only — NEVER as absolute
certification**. Split results by physical ball and session, compare all variants on the **exact
same shots (paired diffs)**, and always report **accuracy error AND valid-output (abstain) rate
together**. Keep in mind finite-sample limits (e.g., 0 failures in 100 independent shots still
allows a `~3%` one-sided 95% upper failure bound).

| Batch | Role | Tag | Target Count | Collection Protocol |
| :--- | :--- | :--- | :---: | :--- |
| **1A — Static 3D Ball Grid** | Dev | `static_grid` | 15–25 stereo pairs | Static ball placed across center, `±X` FOV edges, near/far `Y` depth, low/tall tee, and elevated positions, anchored on/next to ChArUco board (`< 0.5 mm` 3D truth). |
| **1B-stat — Indexed Static Rotation** | Dev (geometry only) | `spin_stat_<deg>_<axis>` | 25–40 pairs | Ball on needle/rod + degree wheel: `0° → 5°, 10°, 20°, 35°, 50°, 65°` around backspin, sidespin, and 45° tilted axes; repeat for **unmarked white** and **Sharpie-marked** balls. |
| **1B-dyn — Real-Motion Spin Truth *(REQUIRED for C2/C5)*** | Dev / Spin Validation | `spin_dyn_<rpm>` | 20–30 captures | Either **(a) separately resolved single-flash exposures on a motorized spinner with synchronized optical encoder angle truth** (`2,500–11,000 RPM`, `8–25 µs` — NEVER multi-flash in one exposure, which superimposes all rotations!) OR **(b) an independent moving-ball reference with measured combined reference-angle uncertainty at the actual flash times** (`σ_ref ≤ 0.25°` required before judging C2; note `1,000 fps` alone is `66°/frame` at `11,000 RPM` and a `0.5°` budget is `7.6 µs` timing error *before* marker-tracking error!). |
| **1C — Hard Negatives & Ambient** | Dev | `hard_neg` | 30–50 captures | Empty mat + tee (lights on/off, ambient NIR glare), `15+` ball-free practice swings (chrome clubhead, shaft, white shoes/glove), ball+clubhead at address, and 3 dark frames. |
| **1D — Multi-Club Live Shot Bank** | Dev | `live_<club>_<ball>` | 60–100 hits | `10` putts/chips (overlapping strobes), `15–20` wedges (`25°–40°` VLA, `7k–11k` RPM), `20` mid-irons (straight + `±10°` HLA + draw/fade), `15–20` drivers/3W (`120–165+` mph). Mix plain white urethane, yellow/matte, and marked balls across varied tee spots. Log manual total attempted hits independently alongside `attempts.jsonl`. |
| **1E — Reference Launch Monitor *(MANDATORY for absolute claims)*** | **Certification** | `ref_lm` | 50–100 hits | Simultaneous capture alongside a commercial photometric LM (GCQuad / Launch Pro / Eye Mini / TrackMan) with matched CSV `(event_key, club, ball_type, ref_speed_mph, ref_vla, ref_hla, ref_backspin, ref_sidespin)`. Required for any claim of improved absolute speed, VLA, HLA, or RPM (shared bias across both cameras can hide behind tighter residuals and `CAM0↔CAM1` agreement). |

---

## 6. Frozen Baseline Scorecard

Freeze these metrics on Batches **1A–1D** (and **1E** when collected) using the Pi 5 offline replay
runner before merging any experiment. Always report `(median, p95, valid_rate %, abstain_rate %)`:

- **Capture Denominator (Authoritative Manual Log + Join Ledger Reconciliation):** Keep an independent external/manual attempt log authoritative and report four separate counts: `(1) clean hits`, `(2) no-trigger misses`, `(3) failed joins` (from `attempts.jsonl`, excluding non-swing faults), and `(4) archive I/O failures`.
- **Detection:** Ball recall (by club & ball type), FP/frame on 1C, `refined == true` %, `clipped == true` %, per-camera whole-ball vertical envelope `min(cy - r - blur_margin)` / `max(cy + r + blur_margin)`.
- **Stereo & Launch:** 1A static 3D bias vs. off-axis `u` (mm), 1D Sampson median/p95 (px), ballistic 3D RMS & leave-one-pulse-out error on `≥ 4`-pulse shots (mm), `STEREO_SOLVED` rate % & Murty rejection count; 1E absolute bias & RMSE for Speed (mph), VLA (°), and raw + mean-subtracted HLA (°).
- **Spin:** 1B-stat & **1B-dyn** geodesic RMSE `‖log_SO3(R_est R_true^T)‖` (raw NN vs. refined), NN basin-failure rate (`> 12°`), **wrong-lock rate (`> 5°` error despite high `match_score`)**, 1D `‖ω_cam0 - ω_cam1‖` & temporal `‖ω_01 - ω_12‖` (RPM), valid-spin rate % (by ball finish & club); 1E absolute Backspin & Sidespin bias/RMSE (RPM).
- **Latency (Pi 5):** Median & **p95 `shot-to-publish`** and **p95 `shot-to-ready`** (archive OFF & archive ON), broken down per stage.

---

## 7. Controlled A/B Experiment Matrix (Prioritized Order)

Test **one change at a time** on the exact same shot set (paired comparisons). Keep only if the
gate passes without regressing valid-output rate or any other metric.

### Phase 1 — Quick Latency & Pre-Gate Wins

| ID | Change | Target Files | Datasets | Keep Gate |
| :--- | :--- | :--- | :---: | :--- |
| **A1a** | **`LetterboxGray` fast path** (resize 1-ch gray once, copy directly into 3 NCNN channels; eliminate full-frame `GRAY2BGR` + `BGR2RGB`) | `ncnn_detector.*`, `lm_main.cpp` | 1D + Pi 5 | Identical detections (IoU > 0.999) + measurable preprocessing ms drop on Pi 5. |
| **A1b** | **Move JPEG `save_images` + `PostImageReady` HTTP off the critical path** (async worker or post-publish) | `v4_shot_session.cpp`, `lm_main.cpp` | 1D + Pi 5 | Measurable drop in p95 `shot-to-publish` with zero increase in p95 `shot-to-ready` or missed shots. |
| **C1** | **Pre-gate before `SpinPredictor`** (`clipped`, `blur_px`, `overlap`, `texture`), **cache prepared `SurfaceInput` crops per `(camera, pulse)`**, **remove `lm_main.cpp` double bilinear resize**, and **pass exact post-resize radius** to `RefineRotation` | `v2_shot_pipeline.cpp`, `lm_main.cpp`, `spin_surface.*`, `spin_predictor.*` | 1B-stat, 1B-dyn, 1D + Pi 5 | `0` `SpinPredictor` calls on failing pairs, lower Pi 5 spin ms, equal or lower 1B geodesic RMSE, no drop in valid-spin %. |

### Phase 2 — High-Value Metrology, Correspondence & Scale Wins

| ID | Change | Target Files | Datasets | Keep Gate |
| :--- | :--- | :--- | :---: | :--- |
| **B0** | **Timing- & radius-aware top-$K$ stereo correspondence before Murty rejection *(100% sensor-agnostic)*:** keep up to $K \le 8$ candidate 1-to-1 assignments within epipolar margin, score jointly with `R_ball = 21.335 mm` depth consistency + `MatchPulsesPhysical3D` ballistic fit, and **still fail closed** if the top 2 jointly scored trajectories are not cleanly distinct | `v2_shot_pipeline.cpp` | 1C, 1D, 1E | Recovers genuine level putts / low-VLA shots previously dropped by epipolar-only Murty ties with **0** false-speed flips (verified on synthetic epipolar-aligned putts + 1D/1E). |
| **A3a** | **Cheap depth-seeded analytical silhouette-center correction *(100% sensor-agnostic — uses only calibrated `K`, `d`, `R_ball`)*:** in undistorted ideal-pixel space relative to `(cx, cy)`, with $s = (R_{\text{ball}}/d)^2$, $\vec{\delta}_{\text{mid}} = (u_{\text{ideal}} - c_x,\; v_{\text{ideal}} - c_y)$, and $r_{\text{mid}}^2 = (\delta_x/f_x)^2 + (\delta_y/f_y)^2$, apply the **exact fixed-range closed-form radial multiplier** $\vec{\delta}_{\text{true}} = \vec{\delta}_{\text{mid}} \cdot \frac{2(1 - s)}{1 + \sqrt{1 + 4 s (1 - s) r_{\text{mid}}^2}}$ *(note: measured limb-center uncertainty & ellipse `sec α` shape dominate small approximation residuals; validated empirically on 1A)* | `stereo_reconstructor.*`, `v2_shot_pipeline.cpp` | 1A, 1D, 1E | Measurable reduction in 1A off-axis 3D depth bias (predicts `2.62 px` @ 360 mm, `1.87 px` @ 426 mm, `1.35 px` @ 500 mm on real `fx≈1234` lenses) and improved 1D Sampson & 1E speed/VLA/HLA accuracy at `< 0.05 ms`. |
| **A2** | **Radiometrically normalized pipeline *(sensor-agnostic across 8/10/12/16-bit & linear/ISP)*:** apply `γ = 1/2.2` / `sqrt` tone curve into YOLO26 **only when `frame.is_linear == true`**, and run `RefineBallCircleSubpixel` on **black-subtracted normalized linear float `[0, 1]`** (full-scale-fraction saturation gate `≥ 0.985`, ball-relative blur ratio `blur_px / radius_px`). *(In live mode with archive OFF, unpack directly from sensor buffer to float `[0, 1]` without retaining a duplicate `raw12_tight` copy.)* | `v4l2_mira220_backend.*`, `v4_ball_refiner.*`, `lm_main.cpp` | 1A, 1C, 1D | Lower `clipped == true` rate on bright close balls, higher `refined == true` %, equal or tighter Sampson p95, zero hardcoded 8-bit/12-bit DN constants. |
| **A1c** | **Dynamic aspect-matched per-camera ROI *(sensor-agnostic — computed from `frame.width/height` & detector `input_w/input_h`, automatic no-op when aspect already matches)*:** validated against **whole ball `cy ± (r + blur_margin)`** per camera, with heuristic full-frame fallback (`detections < 2` OR border-proximity heuristic — **note:** border proximity is *not* a guarantee because a wedge can place pulses 0–1 well inside ROI while pulse 2+ exits completely outside!). **Keep full-frame detection for uncertain trajectories until an independent full-frame holdout validates the crop, and measure p95 fallback latency cost** | `lm_main.cpp` | 1C, 1D + independent holdout + Pi 5 | `0` clipped pulses/trajectories on an independent full-frame holdout (wedges & putts), recall `≥` baseline, FP/frame `≤` baseline, and acceptable p95 latency including fallback invocations. |

### Phase 3 — Higher-Complexity Solvers *(Invest ONLY if Phase 1–2 Data Justifies Them)*

| ID | Change | Target Files | Datasets | Keep Gate & Specific Risks to Check |
| :--- | :--- | :--- | :---: | :--- |
| **A1d** | **Threading A/B (only if profiling shows YOLO dominates latency):** serial 4-thread vs. **two independent 2-thread `NCNNDetector` instances** *(never share one instance across threads — shared `letterbox_buf_`/`resized_buf_`/`letterbox_params_` race!)* | `lm_main.cpp` | 1D + Pi 5 | Keep 2×2-thread only if p95 `shot-to-publish` beats serial 4-thread without memory-bandwidth or thermal regression. |
| **A3b** | **Conditioned 3D unit-ray tangent cone fit** (`û_i · ĉ = cos β`) replacing 2D distorted circle fit in `RefineBallCircleSubpixel`, gated on **angular coverage AND Jacobian conditioning** | `v4_ball_refiner.*` | 1A, 1D, 1E | Keep **only** if it meaningfully beats cheap baseline **A3a** on 1A/1D/1E *and* rejects biased short-crescent arcs under off-axis illumination and motion blur. |
| **B1** | **Gauss-Newton nonlinear reprojection triangulation** (3–4 iters after DLT, limb-residual weighted) | `stereo_reconstructor.*` | 1A, 1D, 1E | Lower 1A 3D RMSE and 1E error at `< 0.1 ms`. |
| **B3a** | **Fixed-gravity 2D stereo trajectory reprojection fit** *(applied ONLY on `≥ 3` pulses where temporal redundancy exists; 2-pulse shots have 0 DoF)* | `v2_pulse_matcher.*`, `v2_shot_pipeline.cpp` | 1D, 1E | Lower leave-one-pulse-out error on `≥ 4`-pulse shots AND equal/better 1E accuracy (lower reprojection RMS alone is NOT sufficient). |
| **B3b** | **Fixed physical-model aerodynamic extrapolation** *(never fit free drag/lift on short shots — chord sagitta is only `0.38–0.84 mm` over `10–15 ms`!)* with explicit contract defining velocity at **first flash (`t_0`)** vs. **impact (`t_impact`)** | `v2_pulse_matcher.*` | **1E (mandatory)** | Keep **only** if it measurably reduces independent **1E** reference speed/VLA bias without adding variance. |
| **C2** | **Sub-degree `RefineRotation` *(sensor-agnostic)*** (`64×64` coarse + `128×128` sub-degree pass or inverse-compositional Gauss-Newton on `so(3)`) + **SNR-relative dark-limb mask** (relative to read noise / ball median signal, not fixed DN) + **exact pinhole ray-sphere mapping** (using calibrated `K`, `d`, `R_ball`) + **dimensionless DoG sigmas** (`0.021·r`, `0.069·r` with `≥ 0.8 px` Nyquist floor) | `spin_surface.*`, `spin_predictor.*` | 1B-stat, **1B-dyn**, 1D, 1E + Pi 5 | Must reduce 1B-stat & **1B-dyn** geodesic RMSE below `0.5°` **without** increasing wrong-lock rate under real motion blur or view-dependent mask support shifts! |
| **C3** | **Photometry A/B *(sensor-agnostic via `frame.is_linear` & normalized float)*:** `6307b22` (live-verified on `1.79`–`1.81`) turns on always-on `raw12_tight` (`gain >= 2`), 12-bit `RefineBallCircleSubpixel` (`4080` DN), `ExtractSquareBallCropLinear` (`CV_32FC1`), and `kPreSpecRatio = 2.0f * ball_median`; Stage-1 `γ = 1/2.2` / `12-bit sqrt` Anscombe tone map when `is_linear == true` remains open for paired A/B (`+0.019` mean / up to `+0.13` peak NCC in offline study) | `spin_surface.*`, `spin_predictor.*`, `v4_ball_refiner.*`, `lm_main.cpp` | 1B-stat, 1B-dyn, 1D | Lower NN basin-failure rate (`> 12°`) and higher valid-spin % / lower error on unmarked white balls. |
| **C4** | **Bounded multi-view & distinct-interval world-frame spin hypothesis scoring *(100% sensor-agnostic)* — `LIVE-VERIFIED` (`cc5f844`, `0d72948`, `1.81` + Option 1A):** Pass-2 wide search with asymmetric Z `[-24, +108]°` (mirrored for LH; `SpinHintCallback` `reverse_z_deg = 55.0°` for `MAT_ROLLING` putts), `max_c4_stereo_pairs = 4`, `extra_peaks` handoff past `z_fallback_threshold = 60.0°`, 3D stereo seed transfer, and **3-tier `SolveJointWorldOmegaSpin`** ($E_2(\omega)$ across distinct intervals + stereo, abstaining fail-closed when alias peaks remain close; `17/18 = 94.4%` published spin on `MidB200` `dataset_midb200_180_mf_v1`) | `v2_shot_pipeline.cpp`, `v2_spin_estimator.*`, `spin_predictor.*`, `lm_main.cpp` | **1B-dyn**, 1D, 1E | Recovers `> 9,000 RPM` high-spin wedges using distinct intervals while maintaining `0` alias wrap errors on 1B-dyn/1E and lowering paired 1E spin RMSE + `CAM0↔CAM1` disagreement. |
| **A4** | *(Zero-Proprietary-Weights, Sensor-Agnostic)* **Classical strobe bright-blob + cone fit** (contrast thresholds relative to frame background/noise, radius bounds derived from calibrated `fx` & hitting-zone depth `[d_min, d_max]`) + **epipolar CAM1 strip search** (+ optional clean-room `32×32` crop classifier) | Offline prototype | 1C, 1D, 1E + Pi 5 | Recall `≥` YOLO26 on 1D, FP/frame `≤` YOLO26 on 1C, Pi 5 detection `< 5 ms`. |
| **C5** | *(Zero-ML, 100% Sensor-Agnostic)* **Physics-bounded world-frame classical spin search (`48×48` → `128×128`)** parameterized in physical `(back, side, rifle)` RPM using calibrated `R_world_from_camera`, `v̂`, and `dt`, scored jointly across valid `CAM0 + CAM1` intervals | Offline prototype | 1B-stat, **1B-dyn**, 1D, 1E + Pi 5 | Must pass **1B-dyn** capture-range and repeated-dimple wrong-lock gate under real motion blur, match/beat C4 on **1E** RPM RMSE & valid-output rate, and run in `< 15 ms` on Pi 5. |
| **C6** | *(Clean-Room Contingency only if C5 underperforms)* Open-weights Siamese 6D rotation CNN trained on **sensor-randomized** synthetic 3D dimpled ball renders (varying gamma/linear tone curves, read noise, blur, illumination angles, and resolution) + independent physical truth (encoder / protractor / manual / reference LM — **zero proprietary model labels**) | Offline training + NCNN | 1B-stat, **1B-dyn**, 1D, 1E + Pi 5 | Strictly beats C5 on unmarked-ball 1B-dyn & 1E accuracy with zero proprietary weights or training derivatives, and generalizes across camera changes. |
| **C7** | **Per-ball clubhead/shaft glare-streak masking & single-camera multi-interval spin corroboration:** Detect/mask or downweight elongated high-DN clubhead/shaft specular streaks cutting across a ball crop (e.g., `cam0 P0/P1` chrome-shaft flares `~3,910 DN` on `yaw0_179_raw12_alt56` `q6`/`q9` where `cam1` had `5/5` clean balls), and allow Tier-2 (`SolveJointWorldOmegaSpin`) to fall back cleanly to uncontaminated pairs or stricter single-camera multi-interval corroboration on the unoccluded camera rather than failing closed on `TIER2_INSUFFICIENT_CORROBORATION`. Also evaluate tighter stationary 3-LED specular halo suppression (preventing false `<= 450 rpm` C4 locks on dim crops like `10 µs` `q2`). | `spin_surface.cpp`, `v2_spin_estimator.cpp`, `v2_shot_pipeline.cpp` | `1D` (`yaw0_179_raw12_alt56` `q5/q6/q9` + full swings), `1B-dyn`, `1E` | Recovers true spin on single-camera shaft-occluded shots (`q6`/`q9`) with zero false low-RPM (`<= 450 rpm`) locks and zero regression on `§6` spin accuracy/corroboration on `1B-dyn` / `1E`. |

### Phase 3.5 — Trigger Architecture A/B: Optical-Only vs. Audio-Only Universal Schedule (`T1`)

**0° camera / 12° uprange sheet optical pilot (`dataset_yaw0_v1` / Step 2a & Step 2b).** Keep the locked mono and rigid stereo calibration. Capture a new target-aligned world pair and use World-Only. The sheet angle is horizontal yaw from normal incidence, not camera yaw, vertical loft or the change between two world poses. For `configure-optical-pilot` Step 2a, the default detection path is **`38.00 mm`** (`path_hundredths_mm = 3800`) and the default short-train optical pilot (`cc5f844`) is **`SHORT 5×20 µs` with `alt_56` (`[56, 98, 65, 79] mm`)** for shots `>= 4.5 mph` (`LUT` + `default` below `4.5 mph`). *(Earlier `39.90 mm` was an empirical FWHM length on `12°`; for straight, level crossing at `12°` uprange yaw `39.90 / cos(12°) = 40.79 mm`, a calibration hypothesis rather than a universal correction for HLA/VLA, depth, or clipping.)*

- Have the firmware owner confirm the runtime path and optical-only mode before the pilot. The Pi does **not** program that path or rescale the measured stereo velocity. Retain the reported speed and transit unmodified. On clean, unsaturated, speed-valid optical reports, `v_beam_mps × adc_transit_ns / 1e6` estimates the path the controller used in mm. Compare `stereo_speed_mps × adc_transit_ns / 1e6` separately, stratified by HLA, VLA and depth. Do not apply the cosine factor twice.
- Keep the LM stopped and in standby during setup. For the supervised out-of-view pilot only, explicitly select `ready_gate = "mat_mark_bypass"` (P6 off, enforcing `>= 2000 ms` cooldown cleanly) in the cockpit at session launch; do not silently override a checked gate. Restore `p6_required` and standby afterward. Keep the 12° datasets untouched. Record manual attempts separately; verify the first joined bundle, new world pose, both `3,360,000 B` RAW12 frames and actual pulse train before continuing. An unknown applied duty is **not** a verified sweep point.

Evaluate whether removing the IR light sheet completely (BOM, PCB area, optical alignment, continuous beam power, and photodiode HPF recovery savings) can achieve daily-play parity for full shots (`14–80 m/s` / `31–179 mph`, chips through drivers) using only the onboard `U16` (`ch7`) acoustic trigger (`2.41 kHz` HPF) + a single speed-blind **ratio-barcoded chirped-geometric strobe pattern**. Firmware `1.73` supported acoustic **backup** with optical priority only; **Firmware `1.74+` (`CAP_F_MIC_ONLY_BEAM_OFF`) adds genuine beam-off `MIC_ONLY`** (`configure-mic-only`), keeping the `1.73` backup cohort separate from `1.74+` true beam-off Step 2b comparisons.

- **Geometry & Scale-Invariance Physics (`0°`-yaw cameras, ball teed `~110 mm` uprange of FOV left edge):**
  - Sound transit (`~450 mm / 343 m/s ≈ 1.3 ms`) + `mic_grace` (`0.2 ms`) + trigger/camera overhead (`~0.5 ms`) gives `t_0 ≈ 2.0 ms` from impact to Pulse 0 — so even an `80 m/s` (`179 mph`) Tour driver enters the FOV (`x ≈ +50 mm`) while the clubhead stays uprange of the FOV!
  - A **strictly geometric** sequence (`t_k = c · r^k`) gives identical ball count and physical spacing across all speeds, **but creates exact `r×` shift ties** in `V2PulseMatcher` (`g[k+1]/g[k] = r` everywhere). Modulating consecutive gap ratios into a **non-repeating barcode** breaks every 4-ball shift tie cleanly (`worst-case 4-ball window mismatch = 8.07 mm RMS >> 0.5 mm tie gate`).
  - **Candidate 13-Pulse Universal Audio-Only Pattern (`T1-A` `10 µs` = `130 µs` ON, `34,870 µs` span; and Step 2b default `t1_a_20us` `13×20 µs` = `260 µs` ON, `34,880 µs` span, `2.34 mC / 6.0 mC` cap):**
    - `rise_intervals_us`: `[820, 810, 1060, 1200, 2010, 2530, 1820, 2350, 4640, 3420, 6960, 7240]`. Firmware custom gaps are **low time**, i.e. subtract the preceding pulse width (`10 µs` for `t1_a` or `20 µs` for `t1_a_20us`) from each interval (`configure-mic-only` handles both automatically).
    - `t_rise_ms`: `[0.00, 0.82, 1.63, 2.69, 3.89, 5.90, 8.43, 10.25, 12.60, 17.24, 20.66, 27.62, 34.86]`
    - Simulated coverage (`500 mm` Mira220 FOV at `385 mm` depth, `x_tee = -110 mm`): **`4–6` clean non-overlapping balls (`>= 40 mm` sep) at EVERY speed from `14 m/s` (`31 mph` short chip) to `80 m/s` (`179 mph` Tour driver)**, with `< 65°` spin pairs from drivers through `9-iron` (note: slow high-spin `22 m/s / 8,500 RPM` lob wedges rotate `89°` per ball diameter on *any* single-frame capture regardless of optical vs. acoustic trigger).
    - Optional variant `T1-B` (keyed pulse width): mark every 4th pulse with a wider `25 µs` brightness/`blur_px` beacon while keeping other pulses `10 µs` sharp for spin so even 2–3 ball subsets carry an overlap-free slot landmark.
  - **Optical-Only Candidate Schedules (`SHORT 5×20 µs` `alt_56` `[56, 98, 65, 79] mm` + `T1-OPT` `[40, 58, 58, 58] mm`):**
    - Step 2a defaults to `SHORT` `5×20 µs` with **`alt_56` (`[56, 98, 65, 79] mm`)** at `>= 4.5 mph` (`alt_53` `[53, 99, 64, 78] mm`, `wide_halfball` `[64, 72, 108, 68] mm`, `t1_opt` `[40, 58, 58, 58] mm`, and `default` also selectable via `configure-optical-pilot`; `LUT` + `default` below `4.5 mph`). `t1_opt` delivers **`7.69 mm`** worst-case 3-ball speed-alias separation across all 10 triplets (`0` ties `< 5 mm`), **`162.0°`** 1-turn (`360°`) spin-wrap disambiguation between gap 0 and gap 1, and a tight non-overlapping `40 mm` front spin pair (`6%` overlap).
- **What `T1` Must Measure Head-to-Head Against Optical-Only (`Step 2`):**
  1. **Acoustic catch rate & threshold sensitivity** (`U16` `2.41 kHz` HPF, `thresh = 120` vs. tuned lower): soft chips (`10–18 m/s`), lob/pitching wedges, mid-irons, drivers, foam/practice balls, and putters (`1–6 m/s`, expected to miss or require a separate putter mode / dual-band mic).
  2. **False-trigger & recovery rate (`1C`):** practice swings, rubber-mat club taps (baseline `< 3.2 codes` vs. `247–2,044` real hits), fat turf-first hits, ambient garage noises (claps, door slams). Measure whether removing photodiode saturation reduces recovery from `2.2 s` (`HPF_TRACK`) to the proposed `< 200 ms`; include the cost of draining any extra frames.
  3. **Image SNR & ambient-glare tradeoff:** compare `13 × 10 µs` (`130 µs` strobe ON, `~36 ms` global shutter) vs. `5`-pulse optical LUT (`50–125 µs` strobe ON, `5–15 ms` shutter) for astroturf mat background brightness and open-garage daylight floor.
  4. **Matcher slot accuracy & spin yield (`1D` / `1E`):** verify `V2PulseMatcher` `kMatchedExact` rate, zero wrong-slot speed jumps on 3–4 ball subsets (incorporating independent review Findings `03`, `04`, `17`), and paired Speed / VLA / HLA / Spin yield vs. Optical-Only.
- **Rev 2 Hardware Decision Gate:** Choose between **Optical-Only (`CR-34` + `CR-35`, deleting `U16` mic — keeps putters, `v_beam`, and short `5–10 ms` outdoor shutter)** vs. **Audio-Only (deleting the light-sheet emitter/optics/demodulator, putter coverage handled separately or omitted)** based on paired bench catch-rate, recovery, ambient-light and putter requirements.

### T2: Adaptive segmented exposure & Multi-Frame PIV (`1.80+`)

**Parallel R&D vs. shipped Multi-Frame `87 fps` PIV (`0d72948`, FW `1.80+`).** `T1` asks what triggers the shot; `T2` asks how to expose it. Keep one authorization, one detected hit, one unchanged flash train and at most one result. FW **`1.80` (`0d72948`)** ships unified **`87 fps` Multi-Frame PIV** (`2` strobe frames + `1` BG frame, `11.50 ms` period, `LINK_SHOT_FRAMES 0x0B`), live-verified on `MidB200` (`dataset_midb200_180_mf_v1`). General multi-window adaptive `T2` beyond `1.80`'s `87 fps` PIV scheduler (`13`-pair `T1-A` / `T2.4` matched A/B) remains parallel R&D.

**Timing and memory budget.** The [Mira220 datasheet (DS000642 v9-00, §§7.6–7.7, 8.2)](https://look.ams-osram.com/m/7591efdbe4af32dc/original/Mira220-1-2-7-2-2-MP-NIR-enhanced-global-shutter-image-sensor.pdf#page=35)
specifies `90 fps` at `1600×1400` RAW12. Figure 15 allows the next exposure during readout
using the common external `REQ_EXP` pin. The controller must request **each** window; do not
start two independent free-running clocks on a hit. At `38.4 MHz` and `304` clocks/row:

- Slave period must exceed `(1928 + 304 × 1400) / 38.4 ≈ 11,133.54 µs`. Global sampling
  takes `50.21 µs`, **not** a full frame of blindness. The [free-running model](../camera-comparison/README.md)
  gives `11,225.83 − 11,188.51 ≈ 37.32 µs` blind at maximum integration. This is **not**
  a measured slave-mode gap or a safe edge margin. Measure the optical boundaries of both sensors.
- [Prior dual-camera streaming](../../Hardware/firmware/PROGRESS.md) at `89.08 fps` and `11 ms`
  exposure supports the bandwidth estimate, not triggered-burst acceptance. Budget `6.72 MB`
  packed per stereo pair (`11.20 MB` with GREY8), about `599 MB/s` packed at that rate,
  plus DMA buffers and processing copies. Preallocate on the Pi, drain both queues during
  acquisition and defer inference and disk writes. A 13-pair burst exceeds the eight buffers
  requested per camera by the [current backend](Software/LMSourceCode/ImageProcessing/v4l2_mira220_backend.cpp).

**Offline fixtures, not trigger settings.** Times are nominal optical integration windows in ms
relative to the first flash rise. The `0.10 ms` lead is illustrative; verify it fits the existing
first-delay and camera handshake budgets without moving the flashes. Slot numbers start at zero.

| Train | Window starts (ms) | Duration each | Slots per pair | Packed stereo total |
|---|---|---:|---|---:|
| `T1-A` above (`34.87 ms` through last fall) | `−0.10, 11.90, 23.90` | `11.5 ms` | `0–7 / 8–10 / 11–12` | `20.16 MB` |
| [Putter](../../Hardware/firmware/src/strobe_profile.c) (rises `0, 5, 35, 65, 95, 145 ms`) | `−0.10, 34.90, 64.90, 94.90, 144.90` | `5.5 ms` | `0–1 / 2 / 3 / 4 / 5` | `33.60 MB` |

Against the same train in one exposure, these windows predict about `3×` and `26×` less
steady ambient signal **per frame**, respectively, not equivalent SNR gains. A near-full-rate
putter control (`11.25 ms` period, `11 ms` integration) needs 13 pairs (`87.36 MB` packed),
including empty windows.

**Experiment sequence and stop criteria**

1. **T2.0 — Offline.** Sweep all LUT bins, putter, `T1-A`, CUSTOM and fallback profiles.
   For each strategy report pair count, bytes, readout spacing and minimum edge clearance.
   Require every full pulse (rise through fall) inside exactly one common CAM0/CAM1 window
   after shutter lag, skew and jitter allowances. Reject infeasible plans before capture;
   never silently move, split, omit or add a flash.
2. **T2.1 — Firmware feasibility and DRY timing.** Review the [single-handshake PIO](../../Hardware/firmware/src/cam_handshake.pio)
   and resource budget before any implementation. Require both camera acknowledgements for
   every window, bounded cancellation/timeout and no further flashes on a failed handshake.
   After independent review and owner approval, characterize minimum reliable retrigger
   spacing and skew with the strobe DRY. Use a timed low-power optical reference to measure
   actual blind gaps; trigger/ack edges alone cannot establish integration.
3. **T2.2 — Pi capture and replay.** The [single-pair joiner](Software/LMSourceCode/ImageProcessing/shot_joiner.cpp)
   rejects extra frames. Keep that rule for the control. In an explicit burst mode, archive
   shot ID, expected pair count, window index, each camera's sequence/timestamp and RAW12,
   requested vs. observed windows and actual pulse membership. Inject dropped, duplicate,
   late and cross-shot frames: reject ambiguous joins, never shift later pairs to fill a hole.
   Detect per frame, then fit one trajectory using flash midpoints, not frame arrival times.
   Do not sum images or confuse an expected empty window with a missing frame.
4. **T2.3 — Integration gate.** Require independent review of the exact firmware/Pi pair,
   lossless stereo replay, zero unexplained drops or split pulses and verified safe termination.
   Preserve all limits and prohibit automatic re-arm. LIVE requires separate owner approval.
5. **T2.4 — Matched A/B.** Hold trigger mode, train, gain, rig and lighting fixed within each
   comparison. Use repeatable motion first, then matched slow shots and fast controls in the
   garage and daylight. Report §6 metrics per attempt, ambient DN, clipping, ball contrast,
   slot errors, peak RAM and queue depth. Keep only where background falls without worse
   capture yield, wrong locks or p95 latency. Defer a `1600×480` putting strip until full-frame
   results justify separate driver, calibration and whole-ball coverage checks.

### T3: Active NIR background suppression

**Parallel R&D — start with existing single-frame captures.** Turf can reflect every flash
while a moving ball occupies a pixel for only one. Test whether removing the stationary NIR
pattern helps recover low shots without mistaking clothing, club shafts or mat edges for balls.
`T3.0–T3.5` need no new flashes, firmware or `T2` support. Keep the original YOLO26 and spin
inputs unchanged. Use residuals first to propose or check candidates; refine centers and
sample ball texture on the original image. Subtracting the turf hidden by a ball can imprint
false texture on its surface.

**First deliverable — paired replay contact sheet.** Start with the `42` archived `12°`
bundles (`34` LIVE, `8` DRY). Include hard turf misses, successful shots and available
ball-free controls; use Batch `1C` for moving pants, shoes, clubheads and shafts. For the
same crop in each camera, show **original / estimated background / white top-hat / black
top-hat / size band-pass / stabilized division / candidates overlaid on original**. Record
shot ID, scale and kernel diameters. Compare methods on the same held-out shots; do not
pool camera views or transfer a background across a rig move. Repeat on `0°` data when available.

**Software-only experiments** (change one variable at a time):

| ID | Test | What to compare |
|---|---|---|
| **T3.0** | White and black top-hats | For black-level-corrected linear RAW12 `I`, estimate broad bright structure by opening `O_d(I)` with a disk of diameter `d`. Compare `I − O_d(I)` with `C_d(I) − I` using closing `C_d` for a ball darker than its surroundings. Keep polarities separate. |
| **T3.1** | Ball-size band-pass | Compare `O_small(I) − O_large(I)` against white top-hat alone. Start with `31 px` small; suppress narrow glints and shafts while retaining ball-scale features. Test touching balls, bright boundaries and partial silhouettes. |
| **T3.2** | Subtraction vs. division | For each background estimate `B`, compare signed `I − B`, stabilized ratio `(I + ε)/(B + ε)` and noise-weighted residual `(I − B)/sqrt(σ_I² + σ_B² + ε²)`. Ratio minus one is normalized difference `(I − B)/(B + ε)`, not an independent detector. Set `ε` from the camera noise floor; validate noise estimates on static controls. |
| **T3.3** | Pi cost vs. detail | Compare full resolution with `4×` downsampling per axis (`400×350`, approximately `7/51 px` instead of `31/201 px`). Upsample only the background before full-resolution correction. Benchmark elliptical vs. separable rectangular kernels, edge artifacts and p95 runtime. |
| **T3.4** | Historical background | Build an aligned, illumination-normalized median per camera from compatible **other** frames. Mask repeated ball locations and moving objects. Exclude the evaluated shot and future frames in online simulations; log insufficient support rather than filling holes with the test image. |
| **T3.5** | Detection A/B (`A4`) | Compare unchanged YOLO26, YOLO26 plus foreground checks, and classical connected components filtered by diameter, circularity, epipolar consistency and pulse trajectory. Measure misses as well as rejected clutter; do not replace YOLO26 on appearance alone. |

**Kernel sizing.** Estimate projected diameter `D_px ≈ fx × 42.67 mm / Z_mm` using each
camera's optical depth. At `fx ≈ 1234 px`, `Z = 330–530 mm` gives roughly `160–99 px`
(`124 px` at `426 mm`). Sweep large **diameters** `151, 181, 201, 225 px`, starting at
`201 px`. Include undersized controls; check off-axis distortion, blur and the largest
projected ball before assuming the opening removes it. A spatial estimate cannot recover
the actual occluded texture.

**Synthetic check only (2026-12-13).** On a noiseless eight-flash scene with a `62 px`
radius disk and `9 px` bright stripe, a `161 px` white top-hat retained nonzero response
on `100%` of both. A `31/161 px` band-pass retained `99.92%` of the disk and `0%` of the
stripe. With a bright mat edge through the center, disk coverage fell to `79.68%` and
`78.17%` respectively. A darker disk on uniform turf gave `0%` white vs. `100%` black
top-hat coverage. These are pixel responses, **not** detection rates or center accuracy.

**Illuminated references — only after the offline comparison**

- **T3.6 — Session or pre-shot reference.** Compare an averaged empty-scene reference
  with the nearest existing, verified ball-free illuminated pair before the swing. Check
  alignment, shadows and moving-clothing ghosts. Never assume a ready-ball probe is empty.
- **T3.7 — Reuse [T2](#t2-adaptive-segmented-exposure) frames.** Prefer an already
  illuminated, clear pair from the same shot. Test masked estimates from unobstructed
  pixels across windows and a hybrid with `T3.4`. A zero-flash window measures ambient
  only; it cannot supply the strobe-lit turf pattern.
- **T3.8 — First clear pair after exit.** With qualified optical speed, predict the
  earliest window after the **trailing edge** clears both calibrated views, accounting
  for path, speed and timing uncertainty. For audio-only or unknown speed, select
  retrospectively from a bounded sequence using trajectory evidence in both views.
  A missed detection or a pre-entry frame is not proof of exit. If uncertain, retain
  the baseline and log why. A dedicated extra pulse changes the `T2` schedule and needs
  separate firmware feasibility, safety review and owner approval; no automatic re-arm.

**Reference scaling and decision gate.** Before digital gain or GREY8 clipping, model
`B(x,y) = A(x,y) × integration_time + R(x,y) × effective_flash_energy`. Normalize the
two terms separately. Use actual pulse membership and widths as a starting estimate,
not proof of optical energy; check the scale on stationary unsaturated patches. Reject
misregistered or contaminated references. Scaling a weak reference amplifies its noise;
neither subtraction nor division undoes photon noise or saturation.

Report §6 paired metrics plus ball/background contrast, clipped fraction, reference rejection
rate, center bias, FP/frame, recall, stereo and spin yield, wrong locks and Pi 5 p95 latency.
Keep a method only for a measured benefit without regression against the frozen control.
Use `1A` for static geometry, `1B-dyn` for spin truth and `1E` for accuracy claims.

---

## 8. Phase 4 — Combined Certification, Pi 5 Soak & Regression Freeze

1. **Combined Paired Evaluation:** Combine all kept variants and run the full scorecard on
   Batches **1A–1E** (reporting paired deltas + valid-output rates split by ball finish and club).
2. **Mandatory Certification Gate (Batch 1E + 1B-dyn):** No improvement is claimed for absolute
   speed, VLA, HLA, or RPM without paired improvement on **1E** (and **1B-dyn** for spin).
3. **Pi 5 Live Soak & Latency Verification:** Confirm p95 `shot-to-publish` and p95 `shot-to-ready`
   targets (archive OFF and archive ON) plus 30-minute closed-enclosure garage soak (`P2`, zero
   frame drops, zero `dmesg` errors).
4. **Permanent Regression Tests:** Add deterministic synthetic/replay cases for every kept change
   into [`Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests/test_v4_pipeline.cpp`](Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests/test_v4_pipeline.cpp)
   (MSVC `/W4 /WX` + ARM64 GCC `-Werror`), keeping all proprietary model files out of git.

---

## 9. Empirical Decision Log & Current Status (Rev 10 — 2026-12-24)

- **Gate & Software Status (`2026-12-24`, current live — `22912ab`):** Formal independent release review last completed at **Firmware `1.74` r2 (`PASS`)**, **Stage 1 `LIVE-once` R4 (`PASS`)**, and **Phase 2 `r3` (`GO — Supervised Prototype Data Collection`**, simulators off). Board 5 (`pitrac2`) is **LIVE & TBYB self-committed on FW `1.86`** (`Dec 23 2026 05:59:15`, `pitrac.bin = 325,308 B`, `caps = 0x0000007f` `CAPS_OUTDOOR_SHUTTER`, Partition A `0x002000` `1,016 KiB` slot, `1.85` fallback in Partition B `0x100000`, `mode = short` auto-synced by `boardd`, `effective_piv_period_us = 8350` / `119.8 fps`, `outdoor_hold_us = 120`, `outdoor_max_hold0_us = 1500`, `pitrac-lm` stopped) with **SW `v1.87` Unified Zero-ML Vision Pipeline** deployed (`ZERO_ML_RELIEF_STEREO` default, opt-in `--spin-backend spincnn`, active dataset `/var/lib/pitrac/shots/dataset_midb200_187_roi1000_v1`). Verified across **`704/704` FW CTests, `elf_audit.py` PASS, `85/85` `boardd`, `24/24` Cockpit JS, `46/46` `test_v4_pipeline`, `9/9` `test_cone_refiner`, `7/7` `test_zero_ml_spin`**. Blind Tier-A scorecard (`21/24` golden): **`0.071 mph`** speed MAE, **`0.039°`** VLA, **`0.114°`** 3+p HLA, **`46.4 RPM`** 3D spin MAE (**`22.5 ms`** med spin vs `286.9 RPM` / `256.7 ms` `spincnn`); `143`-bundle replay **`91/89/82`** MidB200, **`0/11`** outdoor FPs. **Board 1 (`COM5`)** remains silicon-verified on FW `1.79`.
- **Gate & Software Status (`2026-12-19`, historical — post-`0d72948` + uncommitted `1.81` / Option 1A):** Formal independent release review last completed at **Firmware `1.74` r2 (`PASS`)**, **Stage 1 `LIVE-once` R4 (`PASS`)**, and **Phase 2 `r3` (`GO — Supervised Prototype Data Collection`**, simulators off). Board 5 is **LIVE & BOUGHT on FW `1.81`** (`Dec 18 2026 22:08:32`) in Partition B (`1.80` intact in Partition A; `cap_flags = 0x7F` / `127`, `multi_frame_shots = true`) with **`0d72948`** (`1.80` Multi-Frame 87 fps PIV + `LINK_SHOT_FRAMES 0x0B`) + uncommitted **SW Option 1A (`MAT_ROLLING`)** deployed live on `pitrac2` (backup `/var/backups/pitrac-pre-opt1a-181-20261219T130332Z/`), verified across **`658/658` FW host CTests, `elf_audit.py` PASS, `77` `boardd`, `25` M0, `11` Node cockpit, `8` ChArUco, `33+` C++20 `v4_replay_tests`, and `890+` web `def test_`** tests. **Board 1 (`COM5`)** remains silicon-verified on FW `1.79`. Live captures span `yaw12_v1/v2` (`42`), `yaw0_179_raw12_alt56_v1` (`21`), and **`MidB200` `dataset_midb200_180_mf_v1` (`26` shots, `1.80` MF-PIV)**. (Historical Rev 7 baseline at start of §9 was `23/23` C++20.)
- **Phase 0 Live Replay Gate — `PASS` (5/5 `12°` `1.71` `mode=lut` `gain=8` lossless bundles in `dataset_yaw12_v1`, `rig_sha256=3e865e71b59128a5`):**
  - All 5 live shots (`q9_g1`..`q13_g5`) solved `5/5` matched 3D balls (`STEREO_SOLVED`, `publish_eligible=1`, 5-pulse ballistic 3D RMS `0.44–1.26 mm`, LOPO `0.71–1.81 mm`) with **first two live published 3D spin shots**:
    - `q9_g1`: `31.29 mph / VLA 21.52° / HLA +0.26°` · **Spin `1,892` back / `-121` side (`1,901 RPM`)** (`CAM0` `1,901` vs `CAM1` `2,020 RPM`).
    - `q13_g5`: `48.45 mph / VLA 16.25° / HLA +3.82°` · **Spin `2,406` back / `-1,099` side (`2,658 RPM`)** — independent temporal agreement across distinct intervals `P(0→1)` `2.81 ms` (`2,658 RPM`) vs `P(1→2)` `3.14 ms` (`2,656 RPM`, **`2 RPM` / `0.08%`**!).
  - `pitrac_v4_replay --use-raw12` verified **`10/10` cameras `BIT_EXACT`** (`.raw12 → _grey8.pgm`), immutable `rig_sha256`, and **`5/5` `LIVE_PARITY: EXACT_MATCH`**.
- **Experiment #1 — `C1-pregate` ONLY (`PassesSpinPreGates` in `v2_spin_estimator.*` / `v2_shot_pipeline.cpp`): `KEEP` (installed on `pitrac2`):**
  - Zero wasted `SpinPredictor` calls (`calls_failing_pregate = 0` on all 8 real shots); `Dec10 q1/q2` dropped `694 → 448 ms` (`-35.4%`) and `733 → 438 ms` (`-40.2%`), `Dec9 q7` dropped `744 → 131 ms` (`-82.4%`), 100% exact parity.
- **Experiment #2 — `C1-refine-fast` (exact deterministic SoA + single-pass interior bilinear + OpenMP `RefineRotation` in `spin_surface.cpp`): `KEEP` (installed on `pitrac2`):**
  - Profiling revealed `RefineRotation` (`854` single-threaded candidates) consumed `~115 ms / call` (`>90%` of spin time; `MakeSurfaceInput` `2.5 ms`, NCNN `< 10 ms`).
  - Quiet-CPU warmed Pi 5 A/B (`warmup=2, runs=5`) across all 7 real stereo shots (`q9..q13` + `Dec10 q1/q2`): **`100.000% EXACT_MATCH`** (`0.000 RPM` delta on `q9_g1` `1901.370 RPM` & `q13_g5` `2657.745 RPM`) with **`5.0×–5.6×` faster spin stage**:
    - `q9_g1` (live spin): `252.1 → 48.4 ms` spin, **`384.5 → 181.4 ms`** total (`-52.8%`).
    - `q10_g2` (4 calls): `448.4 → 81.9 ms` spin, **`581.0 → 214.7 ms`** total (`-63.0%`).
    - `q11_g3` (2 calls): `190.4 → 38.0 ms` spin, **`322.7 → 170.4 ms`** total (`-47.2%`).
    - `q12_g4` (1 call): `134.7 → 24.0 ms` spin, **`266.4 → 156.9 ms`** total (`-41.1%`).
    - `q13_g5` (live spin): `266.5 → 50.8 ms` spin, **`399.6 → 183.4 ms`** total (`-54.1%`).
    - `Dec10 q1/q2` cumulative vs pre-`C1` baseline: **`694 → 187.7 ms`** (`3.7×`) and **`733 → 188.9 ms`** (`3.9×`).
  - Installed on `pitrac2` with SHA-256 parity (`pitrac_lm` `002e6667…b48e`, `pitrac_v4_replay` `d8777fa7…dba7`).
- **Offline Evaluation — `A3a` Analytical Silhouette Inverse: `DEFERRED` pending Batch `1A` static 3D truth:**
  - Improved Sampson error on `20/25` real moving balls (`median 0.848 → 0.787 px`, RMS `1.458 → 1.424 px`), neutral on 5-pulse moving ballistic RMS (`0.749 → 0.749 mm`, LOPO `1.145 → 1.146 mm`) because limb-center jitter dominates. Re-evaluate once Batch `1A` static off-axis truth is collected.
- **Experiment #3 — `A1a` Bit-Exact `CV11` `NCNNDetector::DetectGray` (`ncnn_detector.*`, `lm_main.cpp`, `v4_replay_cli.cpp`, `v4_camd_main.cpp`): `KEEP` (installed on `pitrac2`):**
  - Caught that OpenCV ARM64 NEON `cv::resize(CV_8UC1, ..., INTER_LINEAR)` differs by `max_diff = 2 DN` (`54,556` px) from `CV_8UC3` `INTER_LINEAR`, shifting a raw unrefined YOLO26 box on `q9_g1` by `1.28 px` and dropping Stage-1 spin!
  - Replaced with a cached 1-channel `11-bit` fixed-point bilinear resize matching OpenCV `CV_8UC3` `INTER_LINEAR` **bit-for-bit (`diff_px = 0, max_diff = 0` across all `337,824` pixels)** and fused `1/255.0f` plane emission + plane `memcpy` (zero `6.72 MB` `GRAY2BGR`, zero 3-channel resize, zero `BGR2RGB`).
  - Quiet-CPU warmed Pi 5 A/B (`warmup=2, runs=5`) across all 7 real `12°` stereo shots (`q9..q13, q20, q21`): **`7/7` (`100.000%`) `LIVE_PARITY: EXACT_MATCH`** (`0.000 mph`, `0.000°`, `0.000 RPM` delta) with **`2.20×–2.31×` faster preprocessing** (`11.4–11.9 ms → 5.07–5.19 ms` combined `cam0+cam1`), cutting end-to-end live 3D spin latency to **`173.5 ms` (`q9_g1`, `-5.9 ms`)** and **`176.4 ms` (`q13_g5`, `-7.4 ms`)**, and non-spin `q21_g10` to **`124.7 ms` (`-7.4 ms`)**.
- **Operational Reliability Fix — `2.0 s` Post-Live-Shot Re-Arm Cooldown (`v4_shot_session.*`, `lm_main.cpp`, `test_v4_pipeline.cpp` Test `22d`): `KEEP` (local + ARM64 PASS; installed on `pitrac2`):**
  - Multi-club `P6`-OFF session (`detect path 39.90 mm`, `q14..q22`) verified `detect path 39.9` matched stereo speed to **`1.5%–1.7%`** on wedges `q20`/`q21`, and uncovered an 11 s J7 Ready LED blackout (`4/4` times) caused by re-arming `~95 ms` after a `9 A` burst while Board 5's `HPF_TRACK` photodiode (`τ = 0.653 s`) was still pegged flat at `4095` → `SHOT_DISARM_SETTLE_ADC_INIT` (`shot.c:1578–1596`).
  - Added configurable `post_live_shot_rearm_cooldown_ms` (`2000 ms` default in `lm_main.cpp`, overridable via `PITRAC_V4_POST_LIVE_COOLDOWN_MS`, `0` default in unit tests) so photodiode HPF decays `~3τ` (`95%`) before `shot arm live` (J7 green in `~2.6 s` instead of `11.1 s`), plus a Firmware `1.72` rail-guard handoff spec.
- **Experiment #4 — `C4` Pass-2 Stereo-Corroborated Wide Spherical Spin Fallback + 3D Stereo Seed Transfer (`spin_surface.*`, `spin_predictor.*`, `v2_shot_pipeline.*`, `v4_shot_session.*`, `lm_main.cpp`, `v4_replay_cli.cpp`, Test `22e`): `KEEP` (enabled by default & installed on `pitrac2`; override with `PITRAC_V4_ENABLE_C4_FALLBACK=0`):**
  - Diagnosed why Stage-1 NCNN missed genuine `< 60°` rotations on **`q20_g8`** (`47.1°` / `2,124/-179 RPM`) and **`q10_g2`** (`2,171/-1,104 RPM`), caught that blurring a zero-mean band-pass DoG cancels dimple lobes (replaced with unblurred stride-2 `6° Z × 8° XY` coarse grid + top-2 full-res refinements), and added sensor-agnostic **3D rigid-body stereo seed transfer** (`CAM1 ↔ CAM0` via $R_{\text{world}}$ projection into peer camera's midpoint basis).
  - Full 20-bundle `dataset_yaw12_v1` A/B on `pitrac2`: **doubled live 3D spin recovery `2/7 → 4/7` (`28.6% → 57.1%`)** (`q10_g2`: `2,171 / -1,104 RPM`; `q20_g8`: `2,124 / -179 RPM`, stereo-corroborated across `CAM0` & `CAM1`!), **`0.0 ms` overhead** on Stage-1 locks (`q9_g1`: `172.8 ms`, `q13_g5`: `176.0 ms`, `EXACT_MATCH`), and **0 false locks** across all 16 other dry/unrecoverable/putt/graze/driver bundles!
- **Experiment #5 — `dataset_yaw12_v2` 42-Bundle Forensic Audit (`1.72` Irons & Drivers) → Physics-Calibrated Stereo Gate (`4.2 / 3.2 px`) + Multi-Exposure Neighbor-Overlap Guard (`0.25`) + Bounded Stereo-Priority `C4` (`v2_shot_pipeline.*`, `v2_spin_estimator.*`, `v4_replay_cli.cpp`, Test `22f`): `KEEP` (installed on `pitrac2`, 2026-12-12):**
  - Captured **22 live `1.72` iron & driver shots** (`dataset_yaw12_v2`, `q3`–`q24`, `236 MB` lossless `.raw12` + `LINK_SHOT_MIC`), proving **`22/22` exact `2.20 s` post-shot re-arms**, **`mic_backup=1` stereo solves up to `99.8 mph`**, `U16` (`ch7`) acoustic map (`0.84` quiet RMS, `< 3.2` rubber-mat taps, `247–341` irons, `1004–2044` titanium drivers), and `shot probe 10` (`9,026 mA`, `-8.0 µs` skew).
  - Across all **42 real stereo bundles (`v1` + `v2`)**, true stereo ball pairs sat at `0.01–3.69 px` Sampson (`0.01–2.67 px` reproj) while every false cross-pulse pair sat `>= 22.7 px` (and `v1/q13`'s static distractor sat at `4.94 / 3.53 px`). Raising `V2ShotPipelineConfig` defaults from `2.5 / 2.5` → **`4.2 / 3.2 px`** **recovered `+5` lost real shots** (`v1/q19` `39.3 mph`, `v2/q4` `54.6 mph`, `v2/q9` `36.1 mph`, `v2/q14` `58.1 mph`, `v2/q23` `78.4 mph`), added `+1..+2` stereo points to 4 more (`v1/q20`, `v1/q21`, `v2/q19`, `v2/q24`), prevented a `+5 mph` wrong-slot fit on 3-skip mat graze `v2/q21`, with **`0` false positives** (`18 → 22` publishable stereo shots).
  - Adding `MaxSameFrameNeighborOverlap` (`max_neighbor_overlap_fraction = 0.25`) skipped 40–57% double-exposed Ball `1`s from `dt[0]=700 µs` bursts (`-27` to `-46 ms` faster on `q7`, `q16`, `q19`, `spin_calls_failing_pregate = 0` on `42/42` bundles) while preserving `4/4` `v1` spin locks (`q9 = 173.3 ms`, `q13 = 175.2 ms`).
  - Also empirically **disproved** two spin hypotheses before touching code: (a) `Z ∈ [-132°, +132°]` wide backspin search produced `0` new stereo locks on `v2`, and (b) clamping specular glare `flat <= 1.15` before DoG degraded `v1/q9` (`0.67 → 0.34`) and `v1/q13` (`0.69 → 0.46`) — `MakeSurfaceInput` remains 100% untouched. Direct visual crop inspection showed why `v2` low-launch shots missed spin: **`8×` accumulated strobe brightness on the astroturf mat behind low balls** + `dt[0]=700 µs` Ball `0`/`1` overlap + dim `10 µs` pulses `2–5` (`28–60 DN`) vs `35 µs` close-ball clipping at `gain=8` — giving exact inputs for `1.72`/`1.73` strobe pattern tuning & dark-backdrop geometry!
  - Synced proven `ATTR{power/control}="on"` + `ATTR{power/autosuspend_delay_ms}="10000"` into `packaging/udev/99-pitrac-mira220-pm.rules` (eliminating `mira220` `-121` → `rp1_cfe_downstream` Oops across `> 10 s` strobe-cal gaps).
- **Experiment #6 — Post-`1.74` Prototyping + `cc5f844`, `6307b22`, `0d72948` (`1.80` MF-PIV), and `1.81` + SW Option 1A (`LIVE` on Board 5 / `pitrac2`):**
  - **Firmware & Trigger Alignment (`cc5f844`, prototyping shots run on Board 5 through `1.74`–`1.77`):** `28 ms` ADC0 watch window on FW `1.75+` (`kAdcWatchWindowV175Us` vs `30 ms` on `<= 1.74`), `pitrac_link.py` synced (`>28 ms`, opcodes `0x06..0x0A`), Step 2a default `configure-optical-pilot` `38.00 mm` + **`SHORT 5×20 µs` `alt_56` (`[56, 98, 65, 79] mm`)**, Step 2b default **`t1_a_20us` (`13×20 µs`, `34,880 µs` span)**, `SpinGateConfig::max_blur_px = 10.0`, asymmetric Z `[-24, +108]°` (mirrored for LH), `max_c4_stereo_pairs = 2`, 3-tier **`SolveJointWorldOmegaSpin`** ($E_2(\omega)$ multi-interval/stereo unwrapper + Guard-C solo), and 2-ball `STEREO_2BALL_ANGLES_ONLY` / `HLA_ONLY`.
  - **`RAW12` Linear Refiner/Crops & `ready_gate` (`6307b22`):** Always-on `raw12_tight` (`shot_analogue_gain >= 2`), 12-bit `RefineBallCircleSubpixel` (`raw12_saturation_dn = 4080` DN), **`ExtractSquareBallCropLinear`** (`CV_32FC1` gain-matched linear crops), **`kPreSpecRatio = 2.0f * ball_median`** in `MakeSurfaceInput`, and explicit `ready_gate` (`p6_required` / `mat_mark_bypass` with `>= 2000 ms` cooldown + `min_behind_sheet_m = 0.042` m) persisted in `meta.json`/`attempts.jsonl`.
  - **Hardware State (`2026-12-17`):** Both Board 1 (`COM5`) and Board 5 are silicon-verified and bought on **`1.79`** in Partition B (`1.78` fallback in Partition A on Board 5, automatic Pi 5 repower verified), and first live `1.79` + `6307b22` `RAW12` Step 2a Runs 1–4 (`q1–q21`) have been collected (see below).
- **2026-12-17 — First live FW `1.79` + `6307b22` RAW12 validation (`dataset_yaw0_179_raw12_alt56_v1`, Runs 1–4, `q1–q21`):**
  - Board 5 OTA'd to FW `1.79` (Slot B bought, automatic Pi repower).
  - **Run 1 (`q1–q4`, unintended `8×10 µs` `upstream_driver` fallback before clicking `2a`):** `0/42` `>= 4080 DN` sat, dim `10 µs` faces (`40–150 DN` above bg), `q2` false `362 rpm` lock on stationary 3-LED specular halos after `0.7 ms` `P0/U0` overlap.
  - **Run 2 (`q5`, `q6`, `q9`, `SHORT 5×20 µs` `alt_56`, `path=38.0 mm`, backed up `10 cm`):** `5/5` non-overlapping stereo balls, `0.21–0.49 mm` 3D RMS, `0/30` `>= 4080 DN` sat, `v_beam` `-11.3%` to `-13.9%` (`42.8–44.1 mm` effective chord → tested `path=43.0 mm` in Run 3), `analysis_us = 2,437–2,815 µs` (`cmp_transit_us = 2.85–3.68 ms > 2.5 ms` overlap floor), `q5` locked `3,145 rpm` while `q6`/`q9` hit `TIER2_INSUFFICIENT_CORROBORATION` due to chrome shaft flare across `cam0 P0/P1` (`cam1` spotless) — logged as **`C7`** above.
  - **Run 3 (`q10–q15`, driver + `path=43.0 mm`, `SHORT 5×20 µs` `alt_56`):** `q15` (`79.5 mph`, `cmp_transit_us = 2,243 µs <= 2,500 µs`) exercised FW `1.79` early `BURST` overlap and cut `analysis_us` to **`2,225 µs`** (**`1,787 µs` post-trigger** vs. `2,643–3,192 µs` on `1.74`/`1.75` at matched `cmp = 2.0–2.4 ms` = `~0.85–1.40 ms` faster; `shot stage` USB-CLI profiling logged in [`BURNDOWN.md`](../../BURNDOWN.md) to locate the remaining `~1.8 ms`). `v_beam` landed within `+3.9%` (`q13` `64.6 mph`) / `+7.1%` (`q15` `79.5 mph`) with `0/24` `>= 3800 DN` sat and zero clubhead overlap.
  - **Run 4 (`q16–q21`, 3 drivers + 3 irons, `SHORT 5×20 µs` `alt_56`, `path = 43.0 mm`):** Captured `4` clean airborne shots (`q17` `72.1 mph` locked `3,190 rpm` via `PASS1_STEREO_AGREED`, `q19` `47.2 mph`, `q20` `45.6 mph`, `q21` `33.9 mph` lost to `AMBIGUOUS_TIMING` `6`-skip ghost tie) plus `2` mat bounces (`q16`, `q18`, cleanly caught as `NON_BALLISTIC_BOUNCE`).
  - **False/partial triggers (`q7–q8`, `q10–q12`, `q14`):** `cmp = 49.1–72.8 ms` (`fb=7` `SHOT_FB_WINDOW_CLIP_PUTT` on shoe/waggle crossings, `q14` bare hand teeing over `x=525` railed ADC5) inside `blocked_max_us = 80 ms` under `mat_mark_bypass` — future UX/FW wiring option: expose `blocked_max_us` (`~12–20 ms`) for non-putting `SHORT` full-swing sessions.
  - **Offline Forensic & Replay Analysis across ALL 21 Shots (`q1–q21`, 11 clean airborne shots — SW handoff verified):**
    - **Live `6307b22` baseline:** `10/11` kinematics (`q21` lost to `AMBIGUOUS_TIMING`), **`3/11` (27%) true spin** (`q1`, `q5`, `q17`), and **`1/11` false spin lock** (`q2`, `51.4 mph` / `VLA 14.5°`, falsely locked at `B=-47, S=+340, TOT=362 rpm` via `PASS2_C4_STEREO_AGREED`).
    - **Root causes diagnosed & proven via warp contact sheets + exact Stage-C simulation:**
      1. *DoG outer limb halo & 3-LED specular moat (`spin_surface.cpp`)*: Standard `MakeSurfaceInput` with `kGlareLevel=1.15` dilated the 3 bright strobe LED dots + bright center into huge dead masks (`43%–59%` valid coverage) and bled an ~18 px stationary dark doughnut moat + bright outer limb ring into the DoG, starving real logo/dimple correlation and creating a fake `R_local ≈ I` peak. Decoupled **`MakeSurfaceInputNormalized`** (`kGlareLevel=1.35`, `5×5` ellipse dilation, normalized-convolution DoG over `valid_native`) raised usable coverage to **`92%–98%`** with zero stationary rings (keeping `MakeSurfaceInput` unchanged for Stage-1 NCNN `in0`/`in1`).
      2. *XY search ceiling (`spin_predictor.cpp`)*: `xy_max_deg = 24.0` truncated heavy sidespin (`q9`, `q19`, `q20` sat at `~25°–32°` XY); widening to **`xy_max_deg = 36.0`** (`23×9×9 = 1,863` coarse poses, `1.65×`; refined reach `±44°`) unlocked `q9`, `q19`, `q20`.
      3. *Pair budget (`v2_shot_pipeline.hpp`)*: Raising **`max_c4_stereo_pairs` `2 → 4`** (still early-exiting on first lock) unlocked `q19` on pair #3 (`P4→5`) and `q20` on pair #3 (`P3→4`) when shorter pairs had blank/shadowed hemispheres.
      4. *`q2` false-lock root cause & Stage-C `G1`/`G2` guards (`v2_shot_pipeline.cpp`)*: On `q2` (`P1→2`), two blank dimple hemispheres correlated at local identity (`loc = 1.4° / 3.3°`, `sc = 0.43 / 0.33`, `margin = 0.29 / 0.16`); `ComputeContinuousMidpointViewOffsetsDeg` then subtracted the `~4°` ball-translation viewing shift on **both** cameras, creating an identical fake `~340 rpm` pure sidespin (`diff = 71 rpm`) that fooled `PASS2_C4_STEREO_AGREED`. Adding Stage-C **`G1`** (reject `back_spin_rpm < 0` on `is_forward_airborne_shot`, falling through to Tier-2) and **`G2`** (on `is_fast_airborne_shot`: `speed >= 10 m/s && vla >= 3°`, reject `(loc_deg[0] < 6° && loc_deg[1] < 6° && total_spin < 1000 rpm) || total_spin < 600 rpm`) eliminated `q2`'s false lock with zero false rejections.
      5. *`q21` `AMBIGUOUS_TIMING` multi-skip ghost tie (`v2_pulse_matcher.*`)*: `V2PulseMatcher` enforced `max_interior_skips = 2` per gap but had no **total** skip cap, allowing a high-total-skip ghost across the 13-pulse schedule (`0..12`) to tie out the clean 0-skip 6-ball assignment (`[6,7,8,9,10,11]`, `observed_span_us = 19,190 µs`, `rms = 0.86 mm` vs `1.59 mm`, margin `0.73 mm < 1.0 mm`). Adding **`max_total_interior_skips = 2`** rescued `q21` (`33.9 mph`, margin `0.73 → 5.39 mm`) and widened `q17/q19/q20` margins with zero regressions on all 21 shots.
      6. *Negative result — `v4_ball_refiner` gates MUST stay untouched*: A/B across all 11 airborne shots proved relaxing `rms <= 0.70 / inl_frac >= 0.52` to `1.00/0.40` or `1.15/0.35` made 3D ballistic RMS **worse on 9–10 of 11 shots (`+0.437 / +0.546 mm` mean delta)**.
    - **Combined verified offline result on `q1–q21` (11 clean airborne shots):** 3D kinematics **`10/11 → 11/11` (100%)**, true visually warp-verified spin **`3/11 (27%) → 7/11 (64%)`** (`7/7 = 100%` of trackable shots: `q1` `2,452`, `q5` `3,185`, `q9` `3,112`, `q17` `3,192`, `q19` `3,689`, `q20` `2,767`, `q21` `2,441 rpm`), and false spin locks **`1/11 → 0/11` (0%)**. The remaining 4 (`q2` blank `P1/P2`, `q6` `>108°` fast iron across `3.0–3.5 ms`, `q13` `~55°` sidespin on `P2→3` only, `q15` `~95%` blank hemisphere) were confirmed genuinely unresolvable via wide `z ∈ [-24..132]°, xy ∈ [-54..54]°` probe.
- **2026-12-19 — `MidB200` (`1.80` MF-PIV / `1.81`), SW Option 1A (`MAT_ROLLING`), and Remote-Study Burndown Priorities:**
  - **Hardware & Rig Baseline (`MidB200` + `1.5 mm` Slit):** Vertical stereo stand (`B = 196.70 mm`, `CAM0` lower `+8.0°` pitch, `CAM1` upper `-17.3°` pitch), `28.1°` horizontal uprange light sheet + `1.5 mm` photodiode slit (`L_eff,⊥ = 35.12 ± 2.04 mm`, `0.76 mm` / `2.15%` CV depth-adjusted, `18/18 = 100%` clean `DQ_OK`, `0%` saturation).
  - **Board 5 FW `1.81` (`Dec 18 2026 22:08:32`, Partition B bought, `1.80` in A):** `1.80` (`0d72948`) shipped Multi-Frame `87 fps` PIV (`2` strobe + `1` BG frame, `11.50 ms` period, `LINK_SHOT_FRAMES 0x0B`), yielding **`17/18 (94.4%)` published shots with valid stereo spin** (`14/17` pure `PASS1`) on `dataset_midb200_180_mf_v1` (`26` shots). `1.81` routes non-clipped slow `SHORT` fallbacks (`v_cmp ∈ [0.4*putter_vmin, putter_vmax)`) to `UPSTREAM_PUTTER` and trims `< 4.0 m/s` multi-frame putter pulse widths `25 µs → 15 µs` (`317,708 B` BIN, `+1,780 B` OTA headroom, `12,844 B` free SRAM, `658/658` CTests, `elf_audit.py` PASS).
  - **SW Option 1A (`MAT_ROLLING`) 10-Dataset Historical Replay (`N = 151` shots, 100% SHA-256-matched rigs via `/usr/lib/pitrac/pitrac_v4_replay`):** Live `MAT_ROLLING_PUTT_SOLVED` (`VLA = 0.0°`, constrained KKT horizontal deceleration `v0` fit, tri-state `BounceEvidence`, `SpinHintCallback` `reverse_z_deg = 55.0°`, GSPro eligible; E6/OGS fail closed; backup `/var/backups/pitrac-pre-opt1a-181-20261219T130332Z/`). Achieved **zero Option 1A regressions** and raised `publish_eligible` `77 → 82` (incl. `q10_g10`: `2.416 m/s = 5.40 mph`, `VLA = 0.0°`, `HLA = +3.89°`, `-76/+80 RPM` `PASS1_STEREO_AGREED`).
  - **Verified Remote-Study Burndown Priorities (`2026-12-19` → deployed status `2026-12-21`):**
    1. **Mira220 Vertical ROI (`H = 900` / `1000`) — `SW-3` + `FW 1.82` DEPLOYED & SILICON-TIMED (`2026-12-21`):** Patched `mira220.ko` (`srcversion = A3B86AD4CCE4369EDA8AC0C`, `patch_sha = 89f99762...`, `install-mira220.sh --check` PASS), `V4L2Mira220Backend` `.set_selection` + `pitrac-camd` ROI + `ApplyRoiToRigCalibration` (raw `[1600, 1400]` `rig.json` / `rig_sha256` invariant) + `boardd` `piv_period_us` + `board_v4.js` `cy - roi_y` fix + FW `1.82` `STROBE_PIV_PERIOD_MIN_US = 4500u` (`piv_period_us ∈ [4500, 25000]`, default `11500`). Live ambient Mira220 silicon (`N = 40` frames/cam, `0` drops/errors, `±0.001 ms` jitter, zero strobe): `1600×1400` = `11.218 ms` (`89.14 fps`), `1600×1000` = `8.051 ms` (`124.21 fps`), `1600×900` = `7.259 ms` (`137.76 fps`); `VSTART` (`0x107d`) `cam0` `best_dy = 260/260` & `cam1` `240/240` (`0 px` err); `full_frame: true` ChArUco fallback verified live; default `pitrac-camd` restored to `1600×1400` (`roi_y = 0`).
    2. **Spin Refinements — `SW-2` DEPLOYED (`2026-12-21`):** Stage-C (C4)→Tier-2 seed-leak fix (`B4`) + `12-bit sqrt` Anscombe tone-map (`C2`, `MakeSurfaceInputNormalized` only; Stage-1 NCNN untouched). Full `N = 151` replay: **`+5` net spin locks (`38 → 43`; `36 → 40` on `108` RAW12; `s954486787_q5_g5` solved `-638/-1032/-95` via `TIER2_JOINT_OMEGA_STEREO`)**, `0` kinematics diffs, `0` legacy `meta.json` regressions. (`LimbFit`'s strict `0.70 px` gate stays untouched.)
    3. **Telemetry & Audio (`ADC7` / `Detect_ADC`) — `SW-2` + `FW 1.82` DEPLOYED (`2026-12-21`):** Restored end-to-end `adc_asym_q8` persistence into `meta.json`; decoupled `2a OPTICAL_ONLY` passive `ADC7` logging via `shot mic log` (`0 B` FW flash); FW `1.82` pre-edge rolling quiet `adc_baseline` latch (`<= thr_low` double-buffered `256`-sample blocks) fixes slow-transit (`> 25 ms`) baseline corruption while preserving `DQ_WINDOW_CLIP | DQ_NO_CROSSING` (`SHOT_FB_WINDOW_CLIP_PUTTER`) on `> 30.72 ms` transits. *(Prior `2026-12-19` note considered `C84: 2.2 nF → 6.8–10 nF` / `780–531 Hz`; **superseded `2026-12-21` by `CR-18` A/B — keep stock `C84 = 2.2 nF` / `2.41 kHz` HPF & current `U17` gain**.)*
    4. **PCB v5 Hardware Cleanup:** Retire `U15` (`LM393`) + `Threshold_PWM` (`GPIO44`/`46` freed), add regulated `+2.5 V` reference + `V_ped` pedestal (`CR-02`/`CR-36`), wire `U14.S2` `1 kΩ` fast HPF reset (`CR-35`), integrate `J4` onboard `1.8 V` camera translation (`CR-09`), add `D12` `36 V` clearance + integrated `1.5 mm` slit & shank shield, and **keep stock `C84 = 2.2 nF` (`2.41 kHz` HPF) & current `U17` gain** (`CR-18` closed `2026-12-21`, if keeping `U16` — drivers already reach `2,043–2,044 / 2,047` counts full scale on Board 5).
- **2026-12-21 — FW `1.82` + `SW-2` / `SW-3` / `SW-4` + Patched `mira220.ko` Deployed Live on Board 5 / `pitrac2`:**
  - Pre-deploy backup: `/var/backups/pitrac-pre-sw234-182-20261221T115913Z`.
  - **Board 5 / FW `1.82` (`Dec 20 2026 15:29:15`, UART OTA, TBYB bought itself):** Active Partition A (`0x002000`), `boot_session_id = 1956368531`, `boots = 27`, cleanly `IDLE` (`fault_code = 0`, `safe_off_proven = true`, `pitrac-lm` inactive/stopped). `pitrac.bin = 318,300 B` (`+592 B` vs `1.81`, `+1,188 B` headroom under `319,488 B` `FWU_STAGE_BYTES`), SHA-256 `573C882B09B26EE7F337D47C4F758ED0645A05C6B1BC55B940DC51052899C12C`; `pitrac.uf2 = 636,928 B`, SHA-256 `38A6B7E95E64F758E86DC72AFE3884CE389790B2DC4A3E7DA28BB809D3A071C5`; `elf_audit.py` PASS (`free_above_heap = 12,836 B` / `12.54 KiB`), host CTests `665/665 PASS`. Adds pre-edge rolling quiet `adc_baseline` latch + ROI-ready `STROBE_PIV_PERIOD_MIN_US = 4500u` + shared `strobe_multiframe_crossovers()`.
  - **Native ARM64 `test_v4_pipeline`:** GCC 14.2.0 + OpenCV 4.13.0 strict `-Werror` **`39/39` suites PASS**; installed `/usr/lib/pitrac/{pitrac_lm,pitrac_v4_camd,pitrac_v4_replay}`, `hardware-profile.sh`, `boardd`, and `web-server`.
  - **`SW-4` Web UI:** `/board-v4` tabs `Session` | `Calibration` | `Bench & Firmware` + persistent `Advanced` toggle default OFF, single shared Dual Preview card, retired `2a-LUT` / `t1_a` 10 µs / duplicate `Stop LM` buttons, `#v4-trig-opt-piv-period` dropdown, hidden broken V1–V3 nav links on `is_board_v4`, `/` golfer HUD links routed to `/board-v4` — verified live on `:8080`.
- **Key Operational & Next-Experiment Findings:**
  1. **`detect path 39.90 mm` (`12°`) & `35.12 mm` (`MidB200` `28.1°` + `1.5 mm` slit) verified:** `MidB200` `1.5 mm` slit achieved `18/18` clean `DQ_OK` (`0%` sat, `2.15%` depth-adjusted CV).
  2. **Next bench captures & ROI status:**
     - **Step 1:** Live `MidB200` `2a` `SHORT` (`path = 37.0 mm`, default `1600×1400` @ `11,500 µs`) across slow putts (`1–4 mph`), wedges, irons, and driver to verify `FW 1.82` slow-putt quiet `adc_baseline`, `adc_asym_q8` & passive `ADC7` `mic_diag` logging in `meta.json`, and `SW-2` live spin locks.
     - **Phase 2 (`1600×1000`, `cam0/1_roi_y=80`, `8,350 µs` / `120 fps` PIV) — LIVE PASS (`2026-12-21`, `dataset_midb200_182_roi1000_v1`, `q35–q46`):** `12/12` published, `0` drops/timeouts/clips, `8.349 ± 0.004 ms` (`cam1`) / `8.349 ± 0.009 ms` (`cam0`) exact cadence, epipolar Sampson `0.837 px` med / `1.120 px` RMS (`0.0 px` ROI calibration error), `9/12` spin overall and **`5/5` at `≥ 40 mph`**.
     - **`FW 1.83` Live Validation (`dataset_midb200_183_roi1000_v1`, `q1–q25`, `2026-12-22`):**
       - **Deployed state:** Board 5 **FW `1.83`** (`Dec 21 2026 15:37:30`, `319,180 B`, `+308 B` headroom under `319,488 B` `FWU_STAGE_BYTES` static RAM cap, `12,736 B` free RAM above `.heap`, SHA-256 `6B51F75613B3B2CE198D913022D35781E1E23BAF51D3ADE4E5FCF3EE9727DBC5`), Partition B (`0x100000`), TBYB self-committed (`1.82` on A), `boot_session_id=2613293923`, `mv=5176 mV`, `beam_cfg_duty_pm=250` (`25%`); `pitrac2` rebuilt/installed from `06783b8` + `v1.83` `SHOT_FRAMES[35..47]` telemetry (`pitrac_lm`, `pitrac_v4_replay`, `pitrac_link.py`; pre-1.83 backup `/var/backups/pitrac-pre-183-20261222T025909Z`).
       - **`11,500 µs` vs `8,350 µs` cadence (`1600×1000`, `roi_y=80`, `25%` beam, `8×` gain):** `q1–q13` (`N=13`) ran at MCU boot default `11,500 µs` (`cam0=11.500`, `cam1=11.502 ms`, `N=82` intervals/cam; exposed `piv_period_us` not persisted across reboot): `12/12` real shots published, **`12/12` (`100%`) spin locks** (`q10` non-ball leg shift, `adc_bl=86`, `stalta=1.29×`). `q14–q25` (`N=12`) ran at `8,350 µs` (`cam0=8.349`, `cam1=8.351 ms`, `N=50` intervals/cam): `7/7` airborne shots published (`q16/q23` non-ball; `q18–q20` mat-bouncing drivers accurately rejected as non-ballistic, `v_beam=90.4/103.7/102.3 mph`), **`5/7` spin locks** (`q17` 2-ball `44.6°` sky-ball). Combined: **`19/19` airborne published, `17/19` (`89.5%`) spin locks** (vs Phase 2 `9/12=75%`), **`0` drops/timeouts/clips/faults**.
       - **`short_cmp_piv` rescue (`q11`):** `48.7 mph`, `VLA=55.6°`, `cmp=4,891 µs`, `fb=3`, `rej=NOT_UNIMODAL (0x4, rej_pk=1,662)`: `v_cmp=11.98 m/s (26.8 mph)` vs true `v_horiz=12.32 m/s (27.6 mph)` (`2.7%` err), 4 single-pulse frames `[0,700,11750,23250] µs` (zero double-exposure overlap), locked stereo spin **`1,059 rpm`**.
       - **`refine_reject_mask` findings:** `NOT_UNIMODAL 0x4` clubhead on `q2/q3/q5/q11`; `WIDTHS_FAIL 0x8` clipped putt `q1`; `F_FLAT 0x80` on `q22` `37.1 mph` wedge (locked `1,215 rpm`); `ELIG_ZERO 0x1` on `q16` club arc; `0xe` on `q10` false trigger.
       - **Passive `~224 ms` mic `STA/LTA`:** `25/25` warmed, `0` overruns, **`18/19` (`94.7%`) published HIT** (`≥3.0×`, vs `15/19=78.9%` legacy); all 3 putts (`q1–q3`, `2.7–3.7 mph`) HIT at `7.32–11.16×` (`63.7–88.1 ms` lead); single miss `q5` (`7.8 mph`, `m200_pk=10`, `2.27×` vs quiet `q10=1.29×`) still localized impact at `47.12 ms`; physics fit (`N=18` HIT+pub) **`lead_ms = 105.3 mm / v_mps − 1.48 ms`** (`r=0.9974`, `R²=0.9948`, RMSE `1.89 ms`). Main-board mic hit a **`~95–100 mph` acoustic-crossover limit** (`q19/q20` `m200_lead=0.06/0.00 ms`, `q20 m200_pk=1210 < leg_pk=1470` — ball reaches sheet before sound finishes arriving at `≥105–110 mph`), supporting a remote front-panel PDM mic closer to the tee on PCB v5.
       - **`q25` offline replay diagnosis:** `40.3 mph` wedge `WITHHELD_STEREO_DISAGREEMENT` unlocked **`2,349 RPM`** with `--no-bg-sub` replay; exposed `30–40 mph` wedge gap dead-zone (`0.70 → 7.90 ms` / `111–118° > 108°` CNN ceiling) and `!have_conflict` blocking Pass-2 C4 at `v2_shot_pipeline.cpp:995`.
     - **Phase 2b (`1600×900`, `7,550 µs` / `132 fps` PIV) — queued in `BURNDOWN.md`:** future bench test to evaluate whether `7.55 ms` buys extra mid-speed PIV separation while preserving vertical margin (all 12 Phase 2 shots spanned `y ∈ [290, 930]` in full-frame coordinates, fitting inside `H=900` with `≥ 110 px` top / `≥ 70 px` bottom margin at `roi_y=80`, or `≥ 160 / ≥ 100 px` at `roi_y=130`).
  3. **`2026-12-21` `CR-18` Mic A/B Verdict (Board 1 `C84 = 4.4 nF` / `1.21 kHz` / `50 ksps` vs Board 5 `C84 = 2.2 nF` / `2.41 kHz` / `125 ksps`) & FW `1.83+` Backlog:**
     - Real putts (`N=4`, `2.28–8.12 mph`) & soft lofted chips (`N=3`, `9.37–12.24 mph`, `26–29°` VLA) are `< 0.65 ms` HF broadband clicks (`65–81%` putt / `53–74%` soft-chip energy in `10–25 kHz`; only `1.8–2.4% < 1.2 kHz` on putts, `5.8–7.9% < 2.4 kHz` on chips). Lowering `C84` to `4.4 nF` gave only `+2.9%..+8.4%` (`+0.3..+0.7 dB`) peak gain — offset by `+5.7%` higher noise floor (`~0 dB` net SNR) — while boosting floor tap `#02` (`20.6% < 2.4 kHz`) `+13.7%`. Stock Board 5 matched B1 on `q28` (`180` vs `184` counts, `lead = 24.06 ms`) and read `1.5–2.5×` louder on `q31`/`q33` (`27`/`17` vs `11`). **PCB v5: keep stock `C84 = 2.2 nF` (`2.41 kHz`) & current `U17` gain** (drivers reach `2,043–2,044 / 2,047` counts).
     - **FW `1.83` items — DONE / VERIFIED (`2026-12-22`, `q1–q25`):**
       - **Passive `~224 ms` mic streaming latch** — `25/25` warmed, `0` overruns.
       - **Causal `STA/LTA` energy detector** — `18/19` (`94.7%`) published HIT (`≥3.0×` vs `15/19=78.9%` legacy); putts `q1–q3` `7.32–11.16×`; `lead_ms = 105.3 mm / v_mps − 1.48 ms` (`r=0.9974`, `R²=0.9948`, RMSE `1.89 ms`).
       - **`short_cmp_piv` fallback (`shot.c:2609`)** — `q11` `48.7 mph` / `VLA=55.6°` / `cmp=4,891 µs` rescued with `2.7%` speed error, zero overlap `[0,700,11750,23250] µs`, locked `1,059 rpm`.
       - **`refine_reject_mask` + `reject_peak_dev` (`detect_shot.c:1765`)** — all real rejections cleanly explained (`0x4`, `0x8`, `0x80`, `0x1`, `0xe`).
     - **Post-`1.83` queued items:**
       - **FW prerequisite:** `fw_update` `4 KiB` streaming flash-sector OTA refactor (`+308 B` left under `319,488 B` `FWU_STAGE_BYTES` RAM cap; flash slots have `~705 KiB` free each).
       - **FW minor nit:** `DETECT_MIC_STALTA_F_CLIPPED` threshold at rail (`m200_pk=2,044` on `q16/q18/q19` didn't flag `0x04`).
       - **FW strobe tuning (post-streaming):** `30–40 mph` wedge gap dead-zone (`q25`: evaluate lowering 2nd-pulse-in-`f1` threshold to `~30–35 mph` for a `3–4 ms` / `40–70°` pair instead of jumping `0.70 → 7.90 ms`).
       - **SW / Web UI:** persist `piv_period_us` across reboots (or derive from ROI height) so `1600×1000` doesn't revert to `11,500 µs` (`87 fps`).
       - **SW vision / replay:** (a) add `--verbose-spin` per-pair `(cam0, cam1)` spin/diff logging to `pitrac_v4_replay`; (b) offline test allowing Pass-2 C4 when Pass-1 hits `have_conflict` on tiny-`dt` (`≤1 ms`) / aliased pairs (`v2_shot_pipeline.cpp:995`, `q25` `--no-bg-sub` solved `2,349 RPM`).
       - **PCB v5 / hardware:** remote front-panel PDM mic closer to tee (main-board mic `~95–100 mph` acoustic crossover on `q19/q20`).
  4. **Next latency lever (`A1b` async JPEG + `A1c`/`A1d` YOLO26):** YOLO26 inference (`114 ms`, `66%` of the `173.3 ms` live-spin total) is now the dominant remaining cost.

### 2026-12-22 — `FW 1.84`/SW Deploy & `prototype-loop` (`N = 37`) `bg_sub`/Detector Benchmark

- **Deployed stack (`pitrac2` + Board 5):** FW **`1.84`** (`Dec 22 2026 12:09:01`, Partition A `0x002000`, `1,016 KiB` slot, `2 × 4 KiB` deferred-Sector-0 streaming OTA + `CLIPPED` near-rail `<=16 / >=4079` fix, `1.83` fallback on B) + SW bundle (`41/41` `test_v4_pipeline`, `82/82` `boardd`, `960/960` `web-server`, `23/23` JS) adding `--verbose-spin` + `refined=X/Y`, live `detect_ms/spin_ms/total_ms` logs, Shot History `/history` `cv::max()` Composite + synced multi-frame viewer, `piv_period_us`/`beam_path_mm`/`target_a` persistence, and 1-click Start LM → LIVE + in-RAM strobe cal reuse. Active dataset: `/var/lib/pitrac/shots/dataset_midb200_184_roi1000_v1` (`midb200_184_roi1000`).
- **Verified `prototype-loop` A/B (`N = 37` total: `31` airborne shots, `3` non-ball FP controls, `3` bounce rejects):**

| Variant / Experiment | Verdict | Pub | Spin | FP / Bounce | Key Latency / Notes |
|---|---|---|---|---|---|
| Baseline (`1.83` SW) | Ref | `31/31` | `26/31` | `0/3` FP, `3/3` rej | `YOLO26 bg+det`: `76.5 ms/cam-frame` (`460.7 ms` med, `2.40 s` total on 11-frame putt `q1`) |
| **`A3-C4`** (Pass-2 C4 on stereo conflict, `v2_shot_pipeline.cpp:1192`) | **GO (`1.86`)** | `31/31` | `27/31` (`+q39`) | `0/3` FP, `3/3` rej | `0.000` delta on all other 36 shots |
| `A1(i)+A3-C4` | Eval | `31/31` | `28/31` (`+q25, +q39`) | `0/3` FP, `3/3` rej | `+233..618 ms` C4 shift on `q9/q15/q42` |
| **`A2`** (`strobe_bg` into YOLO on `st==2`, `D009`) | **NO-GO** | — | — | — | Rejected |
| **`A3-mask`** (zeroing legacy NCNN corners) | **NO-GO** | — | — | — | Rejected |
| **Classical `strobe_bg`** (`st >= 3`, `Track B`, `D010`) | **GO (`1.86`)** | `19/19` | `18/19` | `0/3` FP | **`12.4×` faster** than YOLO26 (`37.2 ms` med, `6.7 ms/cam-frame`) |
| **`Hybrid`** (`YOLO26` + `strobe_bg` `st >= 3`) | **GO (`1.86`)** | `31/31` | `28/31` | `0/3` FP, `3/3` rej | Defer `q18/q11/q22` edge fixes + outdoor check to `1.86` |

- **Spin-pair angular resolution (`q25/q17/q39` `WSD` root cause):** `RefineRotation` `1.0°` step equals **`238–476 RPM/deg`** at `dt = 0.35–0.70 ms`, directly validating **`FW-2` (`0.7 + 3.0 ms` dual flash pairs → `55.6 RPM/deg`)**.
- **`1.85`–`1.87` vision roadmap:** **`1.85` (DEPLOYED & LIVE, `2026-12-22`)** (`FW-1` mic-triggered beam-off `putt_12f`, `FW-2` `(0.7, 3.0) ms` dual flash pairs, `FW-3` fast current-verified strobe-cal hint, `FW-LED` unified `GPIO11` ring LED + SW Polish / `60 s` wave-to-wake / per-ball-frame `/history`, `dataset_midb200_185_roi1000_v1`) → **`1.86`** (`SW-1` end-to-end Putt Mode, promote `A3-C4`, hardened `st >= 3` classical `strobe_bg` cutting 12-frame putt latency `~2.4 s → <0.5 s`, Indoor/Outdoor `50 µs` shutter mode + `940 nm` field A/B) → **`1.87`** (gated `FW-4` trigger-delay cut + `SW-3`/`FW-5` mid-shot Mira220 `320–400`-row expanding ROI).

### 2026-12-22 — Outdoor Direct-Sunlight Probe (`s1385287628`) & `FW 1.85` / SW Polish Deploy

- **Outdoor sunlight probe (`s1385287628`, `N = 11` throws, `FW 1.84`, `850 nm` narrowband):**
  - Optical trigger cleanly rejected sunlight (`Detect_ADC` baseline `9–22` codes, `adc_sat = 0` across all 11 throws, including direct sun disk in lens on `q9`).
  - Only `q1` and `q3` had flying golf balls (`q2/q6/q7/q10` hit `late=1` `42–45 ms` single-frame fallback → `76–99.6%` clipped at Mira220 12-bit rail `~3908/3955 DN`; `q4/q5/q8/q9/q11` had no ball).
  - On `q1`/`q3`, `f0` (`hold0 = 881 µs`, `0.00%` sat) proved the **`10 µs` strobe froze every dimple & logo razor-sharp outdoors** (peak `2,587–2,853 DN` vs `292–335 DN` bg = `~8.5×` contrast, YOLO `0.93–0.95`), whereas `f1` (`hold_rest = 8,250 µs`, required by indoor cross-frame PIV straddle) smeared the sunlit ball into a `~300 px` white comet streak.
  - Motivated explicit **`1.86` Indoor / Outdoor shutter mode** (`cam_handshake.pio` `50 µs` HIGH / `8,300 µs` LOW outdoor frames = `165×` less sunlight while preserving 100% of indoor multi-straddle) and **`940 nm` strobe/filter A/B** (`~2.8–4×` outdoor SBR gain; hardware on hand).
- **`FW 1.85` + SW Polish / Wave-to-Wake deploy (`2026-12-22`, Board 5 + `pitrac2`):**
  - **Board 5:** FW **`1.85`** (`Dec 22 2026 15:44:58`, `322,684 B` — first real-silicon streaming OTA `> 319,488 B`! `8.2 s`, `0` retries, SHA-256 `193AA227193FB0F071AE98752752DB0C11FBCBA935E09B4D3F960A1A3450C521`, `690/690` CTests) TBYB self-committed on Partition B (`0x100000`; `1.84` fallback on A), `boot_session_id = 4073110522`, `IDLE`, `fault_code = 0`, `safe_off_proven = true`, `mv = 5180 mV`, `effective_piv_period_us = 8350`.
  - **`pitrac2` SW:** Backup `/var/backups/pitrac-pre-185-20261222T213855Z`; rebuilt & tested on ARM64 (`41/41` `test_v4_pipeline`, `83/83` `boardd`, `961/961` `web-server`, `23/23` JS); active dataset `/var/lib/pitrac/shots/dataset_midb200_185_roi1000_v1` (`midb200_185_roi1000`).

### 2026-12-23 — `FW 1.86` + `SW v1.86.2` Deployed Live & `112+2` Shot ARM64 Classical Detector Gate PASS

- **`1.85` live bench catch (`mode=lut` in flash):** Owner bench smoke on `1.85` caught dimmed first 2 balls + overexposed later balls because Board 5 flash still held `mode=lut` (`10/10/20/26/36 µs` pulse widths). Fixed cleanly in `v1.86` `boardd` via boot-time `mode=short` auto-sync (`_sync_pattern_mode_if_idle_locked`) and `mode=lut` live-arm refusal (`cfg save` remains intentionally gated out of `PS_RUNNING` by the flash-erase safety interlock).
- **`SW v1.86.2` ARM64 verification & `112+2` shot real-data A/B gate PASS (`/tmp/ab_186_2_results.json`):**
  - Native Pi 5 ARM64 build (`ninja -C build_user`, `0` warnings), **`44/44`** `test_v4_pipeline` (`-Werror`), **`85/85`** `boardd`.
  - **112-shot A/B gate (`V4_only_from_high` classical `strobe_bg` `st >= 3` + `A3-C4` + `MAT_ROLLING_VLA_WITHHELD` fallback predicate vs YOLO26 baseline):**
    - **`adm = 83/112` (`+1`, `0` drops vs YOLO `82`)**, **`pub = 81/112` (`+1`, `0` drops vs YOLO `80`)**, **`spin = 73/112`** (`+7` vs `v1.86.0` `66`; indoor `n=97` beats YOLO `72` vs `71`), `classical = 52`.
    - **Latency:** `med_det = 234.9 ms` (**`2.06×` faster** than YOLO `483.1 ms`), `med_e2e = 754.1 ms` vs `970.5 ms`.
    - **Accuracy vs YOLO26:** `MAT_ROLLING` putts (`n=17`) `dHLA signed_med = +0.136°`, `med_abs = 0.207°`, `max_abs = 0.761°`, `dSpeed med_abs = 0.010 m/s`; airborne (`n=63`) `dSpeed% med = 0.02%` (`max 0.55%`), `dVLA med = 0.003°`, `dHLA med = 0.043°`, `dSpin (n=53) med = 5.3 RPM`.
  - **Live `1.85` multi-frame putts (`dataset_midb200_185_roi1000_v1` `q1`/`q2`):** `11/11` `PASS1_STEREO_AGREED`, `dHLA = +0.150° / +0.108°`, `q2` speed `1.851` vs `1.855 m/s` & spin `247.5` vs `246.2 RPM`, total latency **`1,315 / 1,305 ms`** (`~2.0×` faster than YOLO `2,623 / 2,541 ms`).
- **Live deployment (`2026-12-23`, Board 5 + `pitrac2`):**
  - **Board 5:** FW **`1.86`** (`Dec 23 2026 05:59:15`, `325,308 B`, `8.4 s`, `0` retries, SHA-256 `AF1986459BFCA34887A7A5204183499A0520351E436316010EC45585D8177D39`, `704/704` CTests, `elf_audit.py` PASS) TBYB self-committed on Partition A (`0x002000`; `1.85` fallback intact on Partition B `0x100000`), `boot_session_id = 1523910319`, `caps = 0x0000007f` (`CAPS_OUTDOOR_SHUTTER`), `IDLE`, `fault_code = 0`, `safe_off_proven = true`, `mode = short` auto-synced, `effective_piv_period_us = 8350`. Adds Outdoor shutter mode (`outdoor_hold_us = 120`, `outdoor_max_hold0_us = 1500`) + `GPIO11` ring-LED `500 ms` dark trigger flash → `4 s` slow blink polish.
  - **`pitrac2` SW `v1.86.2`:** Backup `/var/backups/pitrac-pre-186-20261223T113035Z`; active dataset `/var/lib/pitrac/shots/dataset_midb200_186_roi1000_v1` (`midb200_186_roi1000`); `pitrac.db` `wake_live_prompt_ui_only = false`, `idle_sleep_sec = 60`; ships `SW-1`/`SW-4` Auto/Full Swing/Putt Mode, Indoor/Outdoor shutter selector, `A3-C4`, and classical `strobe_bg` detector.
  - **Next (`1.87`):** `1.86` bench check + Outdoor `120 µs` & `940 nm` field A/B → gated `FW-4` trigger-delay cut + `SW-3`/`FW-5` mid-shot Mira220 expanding ROI.

### 2026-12-24 — `SW v1.87` Unified Zero-ML Vision Pipeline Deployed Live (`46.4 RPM` Blind 3D Spin MAE, `87.5 ms` e2e)

- **Unified Zero-ML integration (Track 4 + Sprint A + Sprint B):**
  - **Track 4 (`v4_classical_ball_detector.{hpp,cpp}`):** Hardened classical `strobe_bg` primary ball detector with stereo epipolar confirmation (YOLO26 invoked only on classical fallback).
  - **Sprint A (`v4_ball_refiner.{hpp,cpp}` + `v2_pulse_matcher.cpp`):** Exact perspective sphere-cone tangent 3D subpixel limb refiner (`[0.52, 0.88]·r`, `σ_g = 1.6`, 3-point parabolic gradient peak, iterative IRLS Huber with radial-vs-tangent foreshortening `k_cone`) + `185_q1` mat-trough `uncertain_rebound` fix.
  - **Sprint B (`v4_zero_ml_spin_solver.hpp` + `v2_spin_estimator.{hpp,cpp}`):** Default **`zero_ml`** 3D spin backend (`c48` relief-filtered spherical ZNCC + `SA_traj` + independent `cam0`+`cam1` stereo-conflict veto, `ZERO_ML_RELIEF_STEREO`), with lazy-loaded opt-in `--spin-backend spincnn` / `PITRAC_V4_SPIN_BACKEND=spincnn` retained (`spin_bin_sha256=none` in default `zero_ml` mode).
- **Independent blind verification on Pi 5 ARM64 release binary (`PROTOTYPE_READY`, `2/4` reviews `CLEAN`):**
  - **Unit tests:** `test_v4_pipeline` `46/46`, `test_cone_refiner` `9/9`, `test_zero_ml_spin` `7/7` (`OMP=1` & `4`, ARM64 `-Werror` + Windows MSVC), `boardd` `85/85`, Cockpit JS `24/24`.
  - **Blind Tier-A scorecard (`21/24` human-verified golden shots, nominal unmodified rig):**
    - **Kinematics:** Speed MAE **`0.071 mph`** (`max 0.194 mph`, Clean-16 `+0.088%`), **VLA MAE `0.039°`** (`max 0.192°`), **3+p HLA MAE `0.114°`**, 2-ball shank HLA `0.825°` (`3.6×` tighter than `v1.86.2`).
    - **Spin (`zero_ml` default, `19/19` Tier-A airborne + `183_q2` putt):** **3D MAE `46.4 RPM`** (`37.2` med, `91.6` p95, `133.3` max; Back/Side/Rifle `21.3 / 26.7 / 21.2 RPM`, Side bias `-11.5 RPM`), putt `183_q2` **`21.6 RPM`** (`22.3 ms`), median spin compute **`22.5 ms`** (`max 38.9 ms`).
    - **Same-binary opt-in `--spin-backend spincnn` A/B (`18/19` Tier-A locked, `q14` unlocked):** 3D MAE `286.9 RPM` (`243.1` med, `684.3` max; Side bias `-93.6 RPM`), median spin compute `256.7 ms` (`max 1,302 ms`) — Zero-ML is **`6.2×` more accurate** and **`11.4×` faster** with zero ML spin weights loaded.
  - **Full 143-bundle archived corpus:** MidB200 (`122` shots) `adm/pub/spin = 91 / 89 / 82` (up from `88 / 86 / 74` archived live), **`0/11` outdoor FPs**, `0/143` `WITHHELD_ZERO_ML_STEREO_UNVERIFIED`, `185_q1` recovered `MAT_ROLLING_PUTT_SOLVED` (`247.4 ms` e2e, `-350 RPM` roll), `185_q7` vetoed (`3,194 RPM` stereo conflict); live `184_q3` smoke **`87.5 ms` end-to-end**.
- **Live deployment (`2026-12-24`, `pitrac2` + Board 5 `FW 1.86`):**
  - Backup: `/var/backups/pitrac-pre-187-20261224T113357Z`.
  - Installed `/usr/lib/pitrac/pitrac_lm` (`8,490,320 B`, SHA-256 `27268aba…324f`) and `/usr/lib/pitrac/pitrac_v4_replay` (`5,529,184 B`, SHA-256 `0af9fd8d…224f`); active dataset `/var/lib/pitrac/shots/dataset_midb200_187_roi1000_v1` (`midb200_187_roi1000`).
  - **Next:** Live `v1.87` indoor session + **`1E` commercial reference LM side-by-side validation** + Outdoor `120 µs` / `940 nm` field A/B.

