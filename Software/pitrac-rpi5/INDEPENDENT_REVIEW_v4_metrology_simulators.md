<!-- SPDX-License-Identifier: GPL-2.0-only -->
# Independent PiTrac V2 review: stereo vision, launch metrology, spin and simulator delivery

> **Status update (2026-12-13):** Findings `F1–F12` below were remediated across Phase 2 `r1–r3` and superseded for the **Supervised Prototype Data-Collection Gate** (simulators disabled) by the 2026-12-13 **GO** re-review in [`INDEPENDENT_REVIEW_v4_phase2_r3.md`](INDEPENDENT_REVIEW_v4_phase2_r3.md) (`0` Bucket A blockers; Bucket B backlog tracked there). Stage 1 `LIVE-once` R4 retained its `PASS`. Commercial accuracy (`P11`) and live simulator delivery (`P10`) remain deferred.

**Verdict: FAIL for accuracy-certified simulator delivery.** The stereo reconstruction
and rigid-body rotation algebra are fundamentally sound. However, several incorrect
measurements passed the quality gates and reached all three simulator connectors
in offline tests. Correct horizontal launch direction and prevent ambiguous spin,
timing and world-registration solutions from being published before optimizing yield.

| Review scope | Details |
|---|---|
| Date | 2026-12-12 |
| Platform | Board v4, dual Mira220, Raspberry Pi 5 integration |
| Branch | `feature/pitrac-rpi5-integration` |
| Reviewed HEAD | `338924d3cc77ac06350ab517a09068ad2119fdb8` |
| Prior baseline | `462c59cbb422b92a67c8ac9a18b9ca4b8a42299b` |
| Comparison | Production implementation plus scoped `git diff 462c59c..338924d` |
| Previous review | [Wave 3 vision and RAW12 calibration, 2026-12-05](INDEPENDENT_REVIEW_v4_vision_cal.md) |
| Context, not ground truth | [Vision improvement test plan](VISION_IMPROVEMENT_TEST_PLAN.md) |
| Outputs | Ball speed, VLA, HLA, backspin, sidespin, total spin and spin axis for RH and LH golfers; GSPro, OGS and E6 |

This is an **accuracy review**, not a reversal of the earlier prototype/bench-bring-up
gate. Some findings are inherited limitations, not regressions introduced since
`462c59c`. Source line links refer to the reviewed revision. No implementation fixes
are included in this report.

## 1. Findings at a glance

| ID | Severity | Finding | Independent result |
|---|---|---|---|
| [F1](#f1) | Critical | HLA sign reversed for RH and LH | +3° physically right became −3° |
| [F2](#f2) | Critical | High-spin rotation wraps through the spin gate | 9,000 RPM became 444 RPM, or even topspin |
| [F3](#f3) | Critical | Degenerate world registration passes calibration | 90° orientation error accepted |
| [F4](#f4) | High | Incorrect pulse-slot assignment produces plausible measurements | 60 m/s became 42.64 or 115.03 m/s |
| [F5](#f5) | High | Mat bounces pass the ballistic residual gate | −4.27° initial VLA became +2.04° |
| [F6](#f6) | High | Spin selection accepts contradictory camera estimates | Opposite curvature estimates both publishable |
| [F7](#f7) | High | C4 uniqueness margin misses competing rotation peaks | Reported margin 0.595 versus 0.022 against a known competitor |
| [F8](#f8) | High | True 3D total spin is discarded before delivery | 5,467 RPM became 4,571 RPM |
| [F9](#f9) | High | Replay does not reproduce LH configuration | +14° VLA became −13.96° under replay defaults |
| [F10](#f10) | Medium | Lambertian limb bias and imperfect spherical projection | Approximately 2.3 mm synthetic depth error |
| [F11](#f11) | Medium | Timing evidence, provenance and numeric validation are incomplete | Malformed events can remain eligible |
| [F12](#f12) | Medium | Velocity is referenced to first observed flash, not impact | Systematic launch-speed and angle bias |

## 2. Verification and evidence boundaries

| Verification | Result |
|---|---|
| Production C++20 replay suites, MSVC x64 `/O2 /EHsc /W4 /WX` | **24/24 PASS** |
| Python RAW12 and ChArUco suites, Python 3.11, OpenCV 4.11 | **7/7 PASS** |
| Baseline versus optimized rotation scoring/refinement | **44/44 identical** scores and rotation matrices in tested cases |
| Independent distorted stereo projection | PASS |
| CAM0/CAM1 midpoint rotation algebra | PASS |
| C4 bidirectional rotation transfer | PASS |
| RH/LH physical-right direction at connector output | **FAIL** |
| Wrapped high-spin rejection | **FAIL** |
| Degenerate world-registration rejection | **FAIL** |
| Bounce rejection | **FAIL** |

The native build used the 12 production modules from the
[replay test target](Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests/CMakeLists.txt)
and the [production replay suites](Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests/test_v4_pipeline.cpp).
The [calibration tests](Software/LMSourceCode/ImageProcessing/tests/test_raw12_charuco_calibrator.py)
ran separately. Passing existing tests was not treated as proof of physical correctness.

Independent probes covered:

- OpenCV Brown–Conrady forward projection into both cameras, with nonzero radial and tangential distortion.
- A synthetic 234.5 mm vertical baseline, −22° upper-camera pitch, approximately 426 mm
  working distance, focal lengths of 1,234 and 1,237 px, and 0° and 12° rig yaw.
- Independent world rotations converted to each camera's local ball coordinates.
  The production pipeline calculated view offsets, midpoint composition, world
  angular velocity, spin gates, pulse matching and serialization.
- Ray-traced textured and Lambertian spheres, and rendered stereo ChArUco images
  processed by the actual corner detector and registration solver.
- Production Python parsing, SQLite persistence, simulator manager, and connector
  serialization with in-memory writers. `SENT` means bytes reached those writers,
  not that a live simulator accepted or interpreted them.

**Limitations:** The proprietary NCNN weights and lossless live-shot bundles were
not available locally. Exact centers and independently calculated rotation matrices
were injected at the detection/prediction boundaries for the end-to-end math tests.
The image-processing and scoring probes were separate. The scorer comparison used
the two revisions' extracted C++ loops with a common temporary array/matrix adapter,
not a full Pi OpenCV/NCNN build. The results establish counterexamples and algebraic
properties, not their frequency on real shots, ARM64 numerical parity, or vendor
protocol acceptance. Physical gain, skew and illumination were not remeasured.

The review was offline and read-only. All builds, test harnesses, binaries and test
databases were confined to a fresh disposable directory under `%TEMP%`, then removed.
Python ran with bytecode generation disabled. No board, Pi, serial port or live
simulator was contacted. No firmware was built or flashed. No Git writes were made.
The pre-existing change to the independent-reviewer agent definition was untouched.

## 3. Critical findings

<a id="f1"></a>
### F1 — Horizontal launch angle has the wrong sign

**Critical. Reproduced for both handedness configurations.**

Sources: [world axes](Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py#L40),
[HLA calculation](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp#L230),
[spin basis](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L276),
[handedness loader](Software/LMSourceCode/ImageProcessing/v4_rig_loader.cpp#L679).

The calibrated frame is right-handed: +X is nominal RH target direction, +Y is
depth away from the monitor, and +Z is up. For horizontal target direction **f**
and world up **u**, physical right is **f × u**. The spin estimator uses that
direction; the HLA calculation uses **u × f**, its negative.

| Hand | Forward | Physical right | Current positive HLA |
|---|---|---|---|
| RH | +X | −Y | +Y |
| LH | −X | +Y | −Y |

The [existing LH test](Software/LMSourceCode/ImageProcessing/tests/v4_replay_tests/test_v4_pipeline.cpp#L1721)
generates negative Y for an LH shot and expects positive HLA. It therefore checks
the implemented convention, not the requested positive-right physics.

#### End-to-end reference shot

The intended shot was 60 m/s, +14° VLA, +3° physically right of target,
+4,500 RPM backspin, −800 RPM sidespin, and zero target-axis spin. The synthetic
velocity used `v = speed * (cos(VLA) * (f*cos(HLA) + right*sin(HLA)) + up*sin(VLA))`.
The spin vector in RPM was `4500*right + 800*up`. The sign of the physical
right vector changed with the target direction, not with a simulator-side label.

| Metric | Expected | RH | LH |
|---|---:|---:|---:|
| Speed, m/s | 60.0000 | 60.0000 | 60.0000 |
| VLA | +14.0000° | +14.0000° | +14.0000° |
| HLA | **+3.0000°** | **−3.0000°** | **−3.0000°** |
| Backspin, RPM | 4,500 | 4,500 | 4,500 |
| Sidespin, RPM | −800 | −800 | −800 |
| Total spin, RPM | 4,570.56 | 4,570.56 | 4,570.56 |

Actual captured wire values were identical for RH and LH:

| Wire metric | GSPro | OGS | E6 |
|---|---:|---:|---:|
| Speed, mph | 134.2 | 134.2 | 134.2 |
| VLA | 14.0° | 14.0° | 14.0° |
| Horizontal direction | **−3.0°** | **−3.0°** | **−3.0°** |
| Backspin, RPM | 4,500 | — | 4,500 |
| Sidespin, RPM | −800 | — | −800 |
| Total spin, RPM | 4,570.6 | 4,571 | — |
| Spin axis | −10.1° | −10.1° | — |

All three ledger entries became `SENT`. The [GSPro](Software/web-server/sims/gspro_sim.py#L62),
[OGS](Software/web-server/sims/ogs_sim.py#L36) and [E6](Software/web-server/sims/e6_sim.py#L26)
builders pass through the upstream HLA. A physically leftward −3° control shot
returned +3°.

**Correction:** Define positive right once upstream. For normalized horizontal
forward `(fx, fy)`, compute:

```text
v_forward = vx*fx + vy*fy
v_right   = vx*fy - vy*fx
HLA       = degrees(atan2(v_right, v_forward))
```

Add explicitly rightward and leftward tests for RH and LH, including non-axis-aligned
forward vectors. Verify the final connector payloads, not just the native scalar.
Do not add three independent connector-side sign flips.

<a id="f2"></a>
### F2 — A 9,000 RPM wedge can publish as 444 RPM

**Critical. Reproduced with exact rotations, without a neural-network error.**

Sources: [rotation logarithm](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L152),
[65° gate](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L257),
[pair iteration](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L384),
[predictor Z threshold](Software/LMSourceCode/ImageProcessing/spin_predictor.cpp#L196).

```text
rotation_deg = 0.006 * RPM * interval_ms
```

At 9,000 RPM the ball rotates 54° per millisecond. The rotation logarithm returns
the principal rotation. An actual 378.675° turn is indistinguishable from 18.675°
from one rotation matrix alone. The 65° gate checks the latter.

I generated a 32° VLA wedge with five scheduled flashes, using the first four
nonuniform travel gaps `[54, 60, 96, 58] mm`, widths `[10, 10, 35, 35, 35] µs`
and only pulses `[0, 3, 4]` visible. The matcher correctly resolved the slots.

| True speed | True rotation over first visible interval | Published backspin |
|---:|---:|---:|
| 30 m/s | 378.675° | **+444 RPM** |
| 34 m/s | 334.179° | **−695 RPM** |
| 36 m/s | 315.657° | **−1,264 RPM** |

All three passed stereo reconstruction and simulator eligibility. Two changed
backspin into topspin. The 30 m/s case used a 7.0125 ms centroid interval:
`18.675 / (0.006 * 7.0125) = 443.85 RPM`. The same issue reproduced with
six pulses and visible sets `[0, 3, 4, 5]` and `[0, 3, 5]`.

Adjacent **matched observations** need not be consecutive physical flashes.
The pipeline stops at the first successful interval. It does not check whether
a plausible high-RPM rotation completes a full turn during the interval.

The opposite failure also occurs: with all five flashes visible at 40 m/s and
9,000 RPM, the first 54 mm gap gives 72.9°. The synthetic shot solved kinematics
but spin was withheld. The predictor's 60° threshold concerns its Z Euler
component, while the estimator's 65° gate concerns principal rotation magnitude.
They are not interchangeable.

**Correction:** Check observability using actual `dt` and physically plausible
angular velocities. Resolve integer-turn candidates against multiple distinct
intervals before publishing. If ambiguity remains, withhold spin. Raising the
angle thresholds alone does not resolve wrapping.

<a id="f3"></a>
### F3 — World registration can validate a 90° orientation error

**Critical. Reproduced using rendered stereo images and the real ChArUco detector.**

Sources: [Kabsch solve](Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py#L617),
[common-corner selection](Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py#L633),
[world fit and pass criterion](Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py#L890).

The world solver checks common-corner count and fitted 3D RMS, not whether those
corners constrain both in-plane directions. I rendered an 11×8 ChArUco target,
projected it into both distorted cameras, and processed the resulting images.

| Rendered condition | Common corners | 3D RMS | Rotation error | Verdict |
|---|---:|---:|---:|---|
| Correct vertical board | 70 | 0.381 mm | 0.025° | PASS |
| Vertical board tilted 1° | 70 | 0.435 mm | 0.993° | PASS |
| Vertical board labelled mat-flat | 70 | 0.381 mm | **90.020°** | PASS |
| Only one corner row visible | 10 | 0.300 mm | **90.000°** | PASS |
| Correct mat-flat board | 11 | 0.253 mm | 0.178° | PASS |

Ten collinear corners meet the minimum count, but rotation about that line
is unobservable. Kabsch can return a proper rotation with excellent residual
despite the unconstrained degree of freedom. Separately, changing the placement
label rigidly rotates the target coordinates; the same-fit residual cannot
verify that label. A level or target-alignment error is similarly invisible.

An independent 1° world-axis tilt injected into the shot pipeline changed a
14.000° VLA to **13.0015°** with ballistic RMS of only **0.00017 mm**.

#### Rotation validation also admits non-rigid transforms

The [Python importer](Software/web-server/v2_calibration_importer.py#L354) and
[C++ loader](Software/LMSourceCode/ImageProcessing/v4_rig_loader.cpp#L287)
allow orthogonality errors up to `0.05`. A 0.045 shear passed the rotation
checks. A corresponding sheared world transform converted a straight shot
into **2.5766° HLA**. A transpose is no longer an inverse for such a transform.

**Corrections:**

- Reject collinear or poorly distributed common corners using the second
  in-plane singular value, coverage, and number of distinct rows and columns.
  A planar target is expected to have rank two, not rank three.
- Verify world up, target line and placement independently of the fitting RMS.
- Tighten rotation orthogonality and determinant tolerances to match numerical
  precision and serialization error. Reject material shear or scale.
- Validate a separate reference pose or measured direction before promoting
  world registration to simulator use.

## 4. High-severity measurement and delivery findings

<a id="f4"></a>
### F4 — Pulse matching can confidently select the wrong speed

Sources: [assignment enumeration](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp#L154),
[residual and tie rules](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp#L185),
[beam diagnostic](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp#L249),
[stereo correspondence](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L275).

The new global one-to-one stereo assignment improves on the baseline greedy
matcher. Stereo correspondence and temporal assignment are nevertheless separate
optimizations. The matcher accepts speeds between 0.2 and 130 m/s, rejects RMS
above 4 mm, and rejects different relative timings tied within 0.5 mm. Those
rules do not guarantee a unique physical solution.

**Reproduction:** Six scheduled flashes, nominal gaps `[54, 60, 96, 58, 82] mm`,
widths `[10, 10, 35, 35, 35, 35] µs`, 60 m/s, 14° VLA, 3° right, 3,000 RPM
backspin and −500 RPM sidespin. Round cumulative nominal distances divided by
speed to integer rising-edge microseconds, then add half-width. The midpoint
vector was `[5, 905, 1917.5, 3517.5, 4484.5, 5850.5] µs`. Perturb the three
visible centers along the flight direction before projecting into both cameras.

| True slots | Signed position errors, mm | Assigned slots | Reported speed | RMS |
|---|---|---|---:|---:|
| 0,2,3 | +0.7518, −1.5939, +0.8421 | 1,3,5 | **42.6434 m/s** | 0.482 mm |
| 0,2,4 | +0.9058, −1.5477, +0.6412 | 3,4,5 | **115.034 m/s** | 0.473 mm |

The unperturbed first case recovered 60 m/s and slots 0,2,3. The perturbed
first case also changed spin from `3000/−500` to `2196/−366 RPM`. All three
offline connectors dispatched that shot at 95.4 mph. Beam speed was supplied
as 60 m/s, but its consistency ratio did not influence the assignment.

#### Stereo pairing and distractors

The [stereo thresholds](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.hpp#L70)
changed from 2.5/2.5 px to 4.2/3.2 px. The global matcher maximizes pair count,
then minimizes geometric cost. It rejects near-ties at the same cardinality.
It does not jointly evaluate the trajectory, physical ball diameter, detection
confidence, or likelihood of a club-head distraction.

A synthetic candidate with a 5 px horizontal displacement and inconsistent
apparent radii passed at **3.395 px Sampson** and **2.513 px maximum reprojection**
error. This demonstrates the limits of the gates; it is not a measured live
club-head false-positive rate. Two-observation controls on the tested aperiodic
schedules were correctly rejected as ambiguous.

**Correction:** Jointly score correspondence, pulse indexing, physical ball
radius and trajectory consistency. Include per-center uncertainty, skipped
observations, and an uncertainty-weighted beam-speed prior when the beam
measurement is reliable. Preserve competing hypotheses; do not rely on a
fixed residual margin alone.

<a id="f5"></a>
### F5 — Mat bounces are publishable

Source: [ballistic fit](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp#L51).

I generated a five-flash trajectory at 40 m/s horizontal speed with an initial
downward velocity of approximately −3 m/s, a bounce at the second flash at
Z = −99 mm, and post-bounce vertical velocity +2.15 m/s. Gravity acted on
both segments. The contact height here is a synthetic world coordinate, not
a universal mat-height constant.

| Metric | Actual | Published |
|---|---:|---:|
| Initial VLA | **−4.27°** | **+2.0358°** |
| Fitted speed | Non-ballistic trajectory | 40.0253 m/s |
| Trajectory RMS | Impulse inside burst | 2.097 mm |

The shot passed the 4 mm gate. All three offline simulator writers received
89.5 mph and +2.0° VLA. A global RMS alone cannot reliably detect an impulse
inside a short observation window.

**Correction:** Test interval-by-interval vertical velocity changes and registered
mat clearance, including ball radius and position uncertainty. Compare a continuous
ballistic fit with an impact hypothesis. Withhold ambiguous launch measurements.
Do not simply reject every negative VLA: a downward launch and a bounce are
different physical events.

<a id="f6"></a>
### F6 — Spin selection accepts contradictory camera estimates

Sources: [ordinary prediction path](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L399),
[C4 agreement](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L490).

The normal prediction path chooses the higher-scoring camera on the first
interval containing a valid estimate. It does not require agreement.

| Camera | Backspin | Sidespin |
|---|---:|---:|
| CAM0 | 4,500 RPM | −800 RPM |
| CAM1 | 6,000 RPM | +1,300 RPM |

Swapping which camera received the higher synthetic correlation score (0.86
versus 0.72) changed the published shot from left-curving to right-curving.
Neither result triggered an ambiguity veto. A successful first interval
also prevents later intervals from contesting that result.

C4 has an agreement check, but compares only backspin and sidespin, using
`max(450 RPM, 25% of the larger total)` as tolerance. Equal backspin and
sidespin with opposite target-axis components of ±3,000 RPM passed despite
a **6,000 RPM difference in the 3D angular velocity vectors**.

**Correction:** Compare complete world-frame angular velocities in both paths.
Use multiple intervals to resolve disagreement. Preserve legitimate single-camera
estimates only when the available evidence supports them; do not treat a higher
image score alone as proof of the correct curvature.

<a id="f7"></a>
### F7 — C4 can overstate rotational uniqueness

Source: [wide seed and competitor selection](Software/LMSourceCode/ImageProcessing/spin_surface.cpp#L437).

The wide search retains at most two coarse seeds with at least 22° geodesic
separation. It treats refined peaks separated by 15° as distinct, then rechecks
only a limited coarse competitor set. Those rules leave a gap.

In a synthetic texture test, the second surface combined the first surface with
a 1.05-weighted copy rotated by 18°. Independently refining the displaced peak
revealed a competitor that the wide search had missed.

| Measurement | Score |
|---|---:|
| Winning rotation | 0.705 |
| Independently refined competing rotation | 0.683 |
| Margin against that competitor | **0.022** |
| Reported second-best score | 0.110 |
| Reported margin | **0.595** |
| Unique lock | **True** |

The competitor was far enough away to count as distinct after refinement but
too close to receive its own coarse seed. This demonstrates a false uniqueness
claim, not the frequency of aliases on real dimple patterns.

Peer-camera reseeding also makes the second camera a conditional test of a
shared hypothesis, not necessarily an independent discovery. C4 is a fallback,
not a general cross-check of normal successful predictions.

**Correction:** Retain more local maxima, apply consistent geodesic separation
rules, refine close competitors before calculating the margin, and check
predictions over independent time intervals.

<a id="f8"></a>
### F8 — True 3D total spin is lost

Sources: [spin decomposition](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L284),
[JSON serialization](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L674),
[Python shot model](Software/web-server/models.py#L20).

The estimator calculates `RPM_3D = sqrt(B² + S² + R²)`, where R is rotation
about the configured horizontal target direction. The JSON contains only
integer backspin and sidespin. GSPro and OGS reconstruct `sqrt(B² + S²)`.

| Processing stage | Total for B=4,500, S=−800, R=3,000 RPM |
|---|---:|
| C++ estimator | **5,467.17 RPM** |
| GSPro | 4,570.6 RPM |
| OGS | 4,571 RPM |

That is a **16.4% reduction**. A pure 3,500 RPM target-axis rotation became
zero spin on every connector. The configured target axis is not necessarily
the instantaneous 3D velocity axis, particularly on high-launch shots.

Some protocols represent effective two-component spin rather than arbitrary
3D angular velocity. Blindly substituting the vector magnitude while keeping
the same axis could introduce a different physical error. Preserve the full
world vector internally and explicitly define the projection required by each
connector, including the distinction between true total and effective spin.

#### Spin axis and clamping

For normal positive backspin, GSPro and OGS produced the expected −10.1° axis.
For `−800 RPM backspin, +200 RPM sidespin`:

- [GSPro](Software/web-server/sims/gspro_sim.py#L35): −14° from a ratio-based arctangent.
- [OGS](Software/web-server/sims/ogs_sim.py#L36): +45° after `atan2` and clamping.
- [E6](Software/web-server/sims/e6_sim.py#L26): signed components.

GSPro caps speed at 200 mph. OGS clamps VLA to 0–45° and HLA and spin axis to
±45°. E6 bounds speed and both spin components. A synthetic 53.5° VLA and
7,500 RPM sidespin reached OGS as 45° VLA and E6 as 5,999 RPM sidespin.
Verify each vendor's contract before changing these limits. If a shot cannot
be represented faithfully, expose the loss or withhold it rather than silently
presenting the altered measurement as exact.

<a id="f9"></a>
### F9 — LH replay is not equivalent to live processing

Sources: [live session configuration](Software/LMSourceCode/ImageProcessing/v4_rig_loader.cpp#L679),
[archive metadata](Software/LMSourceCode/ImageProcessing/v4_dataset_archive.cpp#L778),
[replay defaults](Software/LMSourceCode/ImageProcessing/v4_replay_cli.cpp#L622).

Live configuration maps `left_handed` to −X. The archive does not preserve
the effective flight direction, and replay constructs a default +X pipeline.
Running an LH shot through that configuration gave:

- **Aperiodic:** rejected because observations were sorted in reverse temporal order.
- **Uniform:** accepted with **−13.9636° VLA instead of +14°** and **+800 instead
  of −800 RPM sidespin**. Speed remained a plausible 59.9905 m/s.

This was a production pipeline probe with the replay configuration, not a
full proprietary-model replay executable run.

Two other parity differences:

- C4 is [enabled by default live](Software/LMSourceCode/ImageProcessing/lm_main.cpp#L1325),
  but [opt-in in replay](Software/LMSourceCode/ImageProcessing/v4_replay_cli.cpp#L723).
- Replay [initializes a clean joined bundle](Software/LMSourceCode/ImageProcessing/v4_replay_cli.cpp#L432)
  rather than reproducing every original join decision.

**Correction:** Archive effective flight direction, feature toggles, relevant
thresholds and join/probe provenance. Restore them by default. Clearly label
overrides as experiments and flag older bundles whose direction is unknown.
Tee side, MCU pattern handedness and the fitted flight direction are separate
settings; verify their intended physical combination for both player setups.

## 5. Image-processing accuracy

<a id="f10"></a>
### F10 — Illumination bias and approximate spherical geometry

#### Lambertian limb localization

Source: [outside-in radial edge selection](Software/LMSourceCode/ImageProcessing/v4_ball_refiner.cpp#L375).

I generated illuminated spheres with true radius 58 px and fixed subpixel
center `(127.25, 128.75)`, varying illumination direction while retaining
the same geometry.

| Illumination angle | Vertical center error | Radius error | Radial RMS | Accepted |
|---:|---:|---:|---:|---|
| 0° | +0.014 px | −0.882 px | 0.053 px | Yes |
| 10° | −1.023 px | −1.168 px | 0.210 px | Yes |
| 15° | −1.677 px | −1.477 px | 0.423 px | Yes |
| 20° | −2.113 px | −1.743 px | 0.668 px | Yes |
| −15° | +1.671 px | −1.504 px | 0.436 px | Yes |

**A low circle-fit residual does not imply an unbiased center.** In a separate
stereo ray trace with a point light 120 mm above CAM0, approximately midway
between the cameras, a representative position gave:

- CAM0 vertical error: −1.79 px.
- CAM1 vertical error: +1.54 px.
- Reconstructed depth error: approximately −2.32 mm.

These are synthetic results, not measured Board 5 correction factors. A constant
translation bias and a position-dependent bias affect velocity differently.
Do not apply a blanket offset. Keep the current 0.70 px RMS, 0.52 inlier-fraction
and angular coverage gates while testing physically constrained silhouettes
or tangent-cone fits.

#### Sibling exclusion, turf and club contamination

The [sibling exclusion](Software/LMSourceCode/ImageProcessing/v4_ball_refiner.cpp#L203)
removes many contaminated annulus samples and rays. It depends on the sibling
being detected and checks selected positions rather than every profile sample.
The outer-intensity guard is not a physical classifier for turf or a club head.
When refinement fails, live processing still passes the original detector
center into the trajectory path.

The [pair and neighbor overlap checks](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L58)
protect spin, not stereo kinematics. Pair overlap is limited to 0.10 and overlap
with another detection to 0.25. The metric is linear diameter overlap, not area:

```text
overlap = max(0, 1 - center_distance / (r1 + r2))
```

For a 42.67 mm ball and a 700 µs interval, assuming side-on projected motion:

| Speed | Travel | Linear overlap |
|---:|---:|---:|
| 30 m/s | 21 mm | 50.8% |
| 40 m/s | 28 mm | 34.4% |
| 60 m/s | 42 mm | 1.6% |
| 80 m/s | 56 mm | 0% |

Observed 40–57% overlap corresponds to about 26–37 m/s projected motion under
this simple model. For substantially faster shots investigate projection,
radius inflation, actual pulse assignment and club contamination.

#### Blur measurement

Sources: [edge-width measurement](Software/LMSourceCode/ImageProcessing/v4_ball_refiner.cpp#L414),
[fallback](Software/LMSourceCode/ImageProcessing/v4_ball_refiner.cpp#L500),
[spin pre-gates](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L193).

Radial 10–90% edge width is not equivalent to full directional motion smear.
A textured disk with 9 px horizontal smear yielded fallback blur **5.68 px**
and texture score 0.231, passing those individual gates. A stationary
Lambertian sphere could yield unknown blur or apparent blur above 12 px.
Motion, defocus, shading and surface texture are conflated.

Estimate motion blur using flash width, reconstructed velocity, the local
projection Jacobian and directional edge-spread measurements. Preserve
fail-closed handling of genuinely unknown blur.

#### Crop centers, resizing and perspective

Sources: [native crop](Software/LMSourceCode/ImageProcessing/v4_ball_refiner.cpp#L717),
[live equalization](Software/LMSourceCode/ImageProcessing/lm_main.cpp#L1276),
[replay equalization](Software/LMSourceCode/ImageProcessing/v4_replay_cli.cpp#L270),
[disk mask](Software/LMSourceCode/ImageProcessing/spin_surface.cpp#L172),
[spherical coordinates](Software/LMSourceCode/ImageProcessing/spin_surface.cpp#L270).

Extraction centers the ball at `(N−1)/2`. The mask and surface model assume
`N/2`. After resizing to 128×128, two independently generated subpixel-centered
targets measured approximately `(63.49, 63.51)`, versus the matcher's `(64, 64)`.

The live and replay radius rescaling itself is correct. Integer crop-size rounding
and the fixed 1.05 padding assumption leave a small residual radius mismatch:
two example effective radii were 61.03 and 61.24 px versus 60.95 px assumed.

The larger limitation is the orthographic approximation. The spherical matcher
does not fully model close-range perspective, off-axis foreshortening or distortion
within the ball crop. Correct midpoint rotation algebra does not remove this
image-formation error.

In ray-traced textured-sphere probes with a near-correct initial rotation,
production crop extraction, an OpenCV reproduction of surface preprocessing,
and the extracted refinement loop:

- A translating, nonrotating ball yielded about **100–144 RPM** apparent spin.
- A `4500/−800 RPM` ball showed component errors of roughly **70–175 RPM**
  in representative cases.

These include finite search resolution and synthetic image formation; they
cannot be attributed exclusively to the half-pixel mismatch.

#### Detector scaling

The [grayscale letterbox](Software/LMSourceCode/ImageProcessing/ncnn_detector.cpp#L174)
maps 1600×1400 into 736×544, with an active image of 621×544 after integer
truncation. [Box decoding](Software/LMSourceCode/ImageProcessing/ncnn_detector.cpp#L443)
uses the original single scale instead of the realized per-axis scales. This
produces a horizontal scale discrepancy of about 0.115%, or **1.84 native
pixels** across the full width. It is a deterministic mapping discrepancy,
not a measured 1.84 px error on every ball.

Test per-axis inverse scaling and consistent pixel-center conventions against
independently projected targets. Avoid changing trained network preprocessing
without an isolated real-model comparison.

## 6. Timing, gravity and aerodynamic physics

### Pulse centroid timing — PASS

The nominal exposure time is calculated correctly:

```text
t_mid[k] = t_rise[k] + 0.5 * width[k]
```

The trace runs through [profile construction](../../Hardware/firmware/src/strobe_profile.c#L224),
[shot profile selection](../../Hardware/firmware/src/shot.c#L1798),
[firmware report](../../Hardware/firmware/src/link_proto.c#L164),
[board-client parsing](Software/LMSourceCode/ImageProcessing/v4_board_client.cpp#L313),
[nominal midpoint](Software/LMSourceCode/ImageProcessing/v4_board_client.hpp#L60),
[ballistic timing](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp#L63)
and [spin interval calculation](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L387).

A 10-to-35 µs transition correctly adds 12.5 µs to the center-to-center
interval. Ignoring it at a 1 ms interval would introduce approximately 1.25%
error. The remaining uncertainty is whether the **optical energy centroid**
equals the nominal electrical midpoint.

At 60 m/s, the stated 16 ns upper skew corresponds to about 0.0028 px at
the representative geometry, negligible compared with center-localization error.

<a id="f11"></a>
### F11 — Timing evidence and admission checks are incomplete

The [board client](Software/LMSourceCode/ImageProcessing/v4_board_client.cpp#L313)
substitutes zero for a missing rising edge or width. Removing one 10 µs width
from an otherwise valid synthetic RPC report still yielded an eligible shot:
59.972 m/s and 4,525 RPM instead of 60 m/s and 4,500 RPM. A `FIRED` report
with zero current peaks also remained eligible in the parser/pipeline probe.

`current_verified` is recorded but does not participate in pulse matching.
Distinguish missing or contradictory evidence inside the watched window from
legitimately unwatched tail pulses. Do not turn an unavailable measurement
into an assumed observation. The counterexamples do not establish that normal
firmware emits malformed reports.

The [Python parser](Software/web-server/shot_admission.py#L54) and
[eligibility check](Software/web-server/sim_manager.py#L318) default missing
provenance to legacy-compatible values. The [Board v4 endpoint](Software/web-server/server.py#L691)
requires an event key but does not independently enforce a complete measurement
contract.

| Offline input | Observed outcome |
|---|---|
| Valid detected live shot | All three connectors `SENT` once |
| Retry with the same event key | No second delivery |
| DRY shot | All three `WITHHELD` |
| Spin explicitly unavailable | All three `WITHHELD` |
| Event key and populated metrics, no validity/trigger/strobe/publication/reconstruction metadata | All three `SENT` |
| Contradictory `MONO_ESTIMATE` with populated metrics and eligible defaults | All three `SENT` |
| Speed supplied as string `"NaN"` | Passed parser and eligibility check; persistence/delivery not claimed |

Native `publish_eligible` requires valid stereo speed/VLA/HLA, not spin.
All three current connectors additionally require spin. A native stereo solve
is therefore not equivalent to a simulator-delivered shot.

**Correction:** Require explicit Board v4 provenance, complete validity flags,
finite physical values, coherent reconstruction mode and valid pulse timing.
Keep legacy compatibility separate. Preserve the correct duplicate, DRY and
unavailable-spin behavior.

<a id="f12"></a>
### F12 — Launch velocity is not impact velocity

The [ballistic fit](Software/LMSourceCode/ImageProcessing/v2_pulse_matcher.cpp#L51)
correctly models `z(t) = z0 + vz0*t − 0.5*g*t²` with `g = 9.80665 m/s²`.
Time zero is the first **observed** exposure midpoint, not club impact and
not necessarily physical pulse zero.

A gravity-only 60 m/s, 14° shot first observed 5 ms after launch returned
**59.9882 m/s and 13.9546°**. That is correct at the first observation,
but not exactly the launch state.

Drag and Magnus acceleration are not modeled. Linear regression after gravity
correction estimates a slope near the observation midpoint for approximately
constant unmodeled acceleration. An illustrative five-sample calculation used
air density 1.2 kg/m³, mass 45.93 g, radius 21.335 mm, drag coefficient 0.30,
lift coefficient 0.20 and initial speed 60 m/s:

| Burst duration | Approximate fitted speed | Approximate VLA | Fit RMS |
|---:|---:|---:|---:|
| 5 ms | 59.950 m/s | 14.032° | 0.032 mm |
| 10 ms | 59.899 m/s | 14.064° | 0.127 mm |
| 15 ms | 59.849 m/s | 14.097° | 0.285 mm |

These are model-dependent estimates, not corrections to apply blindly. Real
coefficients depend on ball construction, speed and spin. Resolve calibration,
timing aliases and spin ambiguity before adding aerodynamic compensation.

## 7. Mathematics and implementation that should be retained

### Stereo reconstruction — PASS

[Stereo reconstruction](Software/LMSourceCode/ImageProcessing/stereo_reconstructor.cpp#L278)
was consistent with independent distorted projection:

- Brown–Conrady coefficient order `k1, k2, p1, p2, k3`.
- Essential matrix `E = [t]x R` and fundamental matrix `F = K1^(-T) E K0^(-1)`.
- Ideal-pixel undistortion, DLT triangulation and positive-depth checks.
- Reprojection into distorted native pixels and CAM0-to-world transformation.

The ideal synthetic projection tests recovered nominal speed and VLA to
numerical precision. This does not establish robustness to bad centers or
an incorrectly registered world frame.

### Spin coordinate transforms and C4 transfer — PASS

The [spin-surface basis](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L39)
accounts correctly for row/column ordering and outward-facing spherical Z.
The [view offsets](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L95),
[midpoint composition](Software/LMSourceCode/ImageProcessing/v2_spin_estimator.cpp#L75)
and [peer transfer](Software/LMSourceCode/ImageProcessing/v2_shot_pipeline.cpp#L507)
are consistent with the following relationships, where `R_A_B` maps B into A:

```text
R_W_C1     = R_W_C0 * transpose(R_10)
R_mid      = V2 * R_local * transpose(V1)
R_world    = R_W_M * R_mid * transpose(R_W_M)
seed_dst   = transpose(R_W_Mdst) * R_world * R_W_Mdst
local_seed = transpose(V2_dst) * seed_dst * V1_dst
```

Both transfer directions, hands and yaw configurations were exercised.
Maximum observed seed-matrix element error was **below 7 × 10⁻¹⁵**.
No transpose, conjugation-order or CAM1 pitch-sign bug was found in this
algebra. These relationships assume valid orthonormal rotations and a
correct local surface representation.

### Optimized rotation refinement — PASS within tested scope

The [optimized scorer](Software/LMSourceCode/ImageProcessing/spin_surface.cpp#L85)
and [refinement loop](Software/LMSourceCode/ImageProcessing/spin_surface.cpp#L303)
were compared with `462c59c` on 32 score/alias cases and 12 rendered texture
cases, including empty masks, low overlap, large rotations and competing peaks.

- Maximum absolute score difference: **0**.
- Maximum absolute rotation-matrix element difference: **0**.

The structure-of-arrays optimization preserved the tested arithmetic and
deterministic candidate ordering. This does not certify ARM64/OpenMP behavior
or the separate C4 uniqueness criterion.

### RAW12 unpack — PASS

The [C++ unpacker](Software/LMSourceCode/ImageProcessing/v4l2_mira220_backend.cpp#L901)
and [Python unpacker](Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py#L56)
agree on pixel order and nibble extraction. A padded two-row probe decoded
to `[291, 428]` and `[340, 338]`. At 8× digital gain the C++ path estimated
pedestal 291 and returned `[12, 81, 37, 36]`.

The live conversion is linear before clipping, with a scene-estimated
25th-percentile pedestal and a 12 DN floor. Background changes can move
that pedestal. It is not equivalent to an independently calibrated sensor
black level. Calibration uses a separate linear 12-to-8-bit conversion.

### Important changes since the prior baseline

The comparison found genuine improvements worth preserving: pose-disjoint
calibration grouping and observability checks for intrinsics, a stereo
held-out metric error check, provisional monocular world pose handling,
physical camera witness checks, global rather than greedy stereo matching,
stricter limb acceptance, sibling exclusion, finite blur checks, continuous
view-offset rotation composition, multiple candidate spin intervals and
persist-first simulator delivery. None independently proves final physical
accuracy. The new C4 search and replay defaults need the additional checks
above. The Python shot model itself was unchanged across the two revisions.

## 8. Upcoming −12° rigid-box rotation

**World-only re-registration is mathematically appropriate** if the complete
assembly moves rigidly and the cameras, lenses, focus and relative mounts
remain unchanged. Do not refit intrinsics or stereo extrinsics solely because
the assembly yaw changes.

Preserve both intrinsic matrices, both distortion vectors, `R_10` and `t_10`.
Re-establish world rotation and translation, physical target direction, mat
plane, actual light-sheet geometry and the ready zone. In particular, verify
the intended 0° camera yaw and +12° uprange sheet against the physical setup.
The [ready-zone basis](Software/LMSourceCode/ImageProcessing/v4_shot_session.cpp#L165)
derives the sheet direction from a CAM0 image boundary and the camera pose;
the world registration alone does not independently measure that boundary.

Independent projection tests recovered the correct world transform at both
12° and 0° yaw while keeping the relative stereo geometry fixed. The existing
[world solver](Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py#L835)
supports the underlying operation. The [combined CLI](Software/LMSourceCode/ImageProcessing/CameraTools/raw12_charuco_calibrator.py#L1142)
refits stereo rather than offering a dedicated world-only workflow.

### Proposed registration acceptance criteria

These are **proposed targets**, not existing verified acceptance limits.

| Check | Proposed criterion |
|---|---:|
| Common stereo corners | At least 30 well-distributed corners |
| Board coverage | Multiple separated rows and columns |
| Independent target-axis error | ≤0.15° |
| Independent vertical-axis error | ≤0.15° |
| World-registration 3D RMS | ≤1 mm |
| Independent known-distance error | ≤0.5% |
| Repeated registration angular spread | ≤0.10° |

Use the upright board as the primary target-axis reference and an independently
levelled mat-flat observation as a cross-check when view coverage permits.
The existing 3 mm RMS criterion alone cannot certify orientation.

## 9. Highest-leverage accuracy improvements

These proposals are distinct from the reproduced defects.

### 9.1 Fit one world angular velocity across cameras and intervals

Retain the NCNN predictor as a hypothesis generator. Instead of choosing one
winning crop pair, estimate a single world angular velocity explaining all
usable observations. For each camera `c` and interval `i,j`, transform its
candidate relative rotations into the world frame, then minimize a robust
weighted rotation discrepancy:

```text
minimize over omega:
    sum(c,i,j) w[c,i,j] * rho(
        norm(log(transpose(R_world[c,i,j]) * exp([omega]x * dt[i,j])))
    )
```

Retain multiple rotation candidates per interval, explicitly search feasible
integer-turn hypotheses and use aperiodic spacing to contest aliases. Separate
independent support from a peer-seeded fit. If competing hypotheses remain
indistinguishable, withhold spin.

### 9.2 Address the conflict between rotation and image separation

At 9,000 RPM, 60° occurs after **1.111 ms** and 65° after **1.204 ms**.
At 30 m/s, the latter permits only **36.1 mm** travel, less than a 42.67 mm
ball diameter. Even the current 10% pair-overlap limit requires roughly
38.4 mm of separation under the simple side-on model.

Slow, high-spin wedges can therefore make the clean-separation and small-step
requirements **physically incompatible**. Threshold tuning alone cannot
solve the problem. Test larger-rotation estimation, partial-disc matching
and multi-interval fusion. No relaxation of hardware safety limits is required.

### 9.3 Joint stereo and temporal reconstruction

Use a bounded joint hypothesis scorer incorporating stereo reprojection,
physical ball radius, center uncertainty, pulse midpoints, trustworthy beam
information, missing detections, mat clearance and trajectory continuity.
Retain the second-best physically distinct solution. A low residual on one
hypothesis is not enough if a substantially different solution remains plausible.

### 9.4 Perspective-correct spherical refinement

Keep the trained predictor input distribution unchanged initially. For the
subsequent geometric refinement:

1. Undistort native pixel rays.
2. Intersect rays with the triangulated sphere of known physical radius.
3. Compute actual surface normals and mutual visibility.
4. Compare texture under candidate rigid rotations.
5. Refine the winning rotation continuously rather than stopping on a 1° grid.

At 0.9 ms, a 1° angular error corresponds to about **185 RPM**. Test continuous
refinement separately from changes to network preprocessing.

### 9.5 Improve calibration and launch reference

Add an independently verified world-axis reference, explicit calibration
uncertainty, a registered mat plane and impact-time reconstruction where
timing evidence supports it. Evaluate bounded aerodynamic back-extrapolation
after the much larger geometric and assignment errors are controlled.

## 10. Recommended implementation and regression order

| Order | Work | Minimum regression evidence |
|---:|---|---|
| 1 | Correct HLA convention | Physical ±3° shots for RH and LH reach all three payloads with the intended signs |
| 2 | Reject degenerate world poses and non-rigid transforms | Single corner row, wrong placement, independent tilt and shear cases fail the relevant checks |
| 3 | Prevent wrapped and contradictory spin publication | 9,000 RPM skipped-flash cases recover the true solution or withhold; opposite-curvature and false-unique cases cannot silently pass |
| 4 | Reject bounces and timing aliases | The F4 and F5 vectors cannot publish bogus speed/VLA; true low launches remain distinguishable |
| 5 | Restore LH and C4 replay parity | The same archived evidence and effective settings reproduce live order, validity and metrics |
| 6 | Preserve 3D spin and define simulator projections | Full vector survives serialization; topspin, longitudinal spin, range limits and missing metadata have explicit outcomes |
| 7 | Implement multi-interval world spin fusion | Independent unequal intervals improve high-spin coverage without accepting ambiguous hypotheses |
| 8 | Improve limb and perspective processing | Compare center bias and spin error on controlled renders and held-out, independently measured real shots |
| 9 | Add launch-time and aerodynamic compensation | Demonstrate lower impact-referenced error against independent reference measurements |

For future evaluation, report **false publishes, withheld shots and signed
measurement errors separately**. Split results by handedness, launch range,
spin range, overlap, skipped flashes, lighting and camera. Do not optimize the
percentage of `STEREO_SOLVED` events at the expense of accuracy.

**Bottom line:** The dual-Mira220 architecture is viable. Retain the calibrated
stereo reconstruction, continuous midpoint rotation math, C4 basis transfer and
optimized scoring implementation. The priority is distinguishing a plausible
fit from a uniquely established physical measurement before sending a swing.
