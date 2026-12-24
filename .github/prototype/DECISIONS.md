# Decisions worth reusing

Check the linked rationale before reopening a settled question. Record new
durable decisions as `date | area | decision and why | evidence | revisit when`.
Prefer links to authoritative records over copying values, status or logs.

- **Hardware timing:** deterministic events belong to hardware peripherals,
  not best-effort CPU scheduling. See [developer guide](../../DEVELOPER_GUIDE.md)
  sections 1.3 and 7. Revisit if the timing requirement or hardware changes.
- **Board-specific evidence:** separate settled design facts from measurements
  that must be repeated per board. See [PROGRESS](../../Hardware/firmware/PROGRESS.md)
  sections 0.5 and 8 for the decision record, and section 9 for the owner's
  deferral of direct-TIA digital demodulation. Revisit that choice only if
  the owner reopens the sensing approach.
- **Pi integration:** preserve the upstream mirror and licensing boundary;
  consult [UPSTREAM_SYNC](../../Software/pitrac-rpi5/UPSTREAM_SYNC.md) before
  changing imports or model distribution. A software test is not evidence
  of live firmware capability; use the [matrix](../../Software/pitrac-rpi5/CAPABILITY_MATRIX.md).
- **2026-12-23 | Vision (SW `v1.87`) | Unified Zero-ML Vision Pipeline defaults:**
  default detector mode is `DetectorMode::kHybrid` (`classical_strobe_bg` on `st >= 2`
  with YOLO26 fallback; forced `kClassical` fails closed on unsupported `st < 2` bursts
  without loading or invoking YOLO26), Stage-1/Stage-2 rim metrology uses the exact 3D
  sphere tangent-cone refiner ([v4_ball_refiner.cpp](../../Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/v4_ball_refiner.cpp))
  with analytic Brown-Conrady Jacobian and zero warmed heap allocations, and default spin
  estimation is `SpinBackend::kZeroMl` (`relief_dft_aniso` `c48/f80` + `SA_traj` +
  fail-closed `> 650 RPM` independent stereo-conflict veto via
  [v4_zero_ml_spin_solver.hpp](../../Software/pitrac-rpi5/Software/LMSourceCode/ImageProcessing/v4_zero_ml_spin_solver.hpp),
  skipping `SpinPredictor` init unless explicitly opted in via `spincnn`).
  Evidence: ARM64 `-Werror` (`test_v4_pipeline` 46/46, `test_cone_refiner` 9/9,
  `test_zero_ml_spin` 7/7, OMP 1 & 4), MSVC `/W4 /WX`, and 12 idle Pi 5 spotlight replays
  (`6.4–211.7 RPM` stereo diff on 9 valid locks; `185_q7` vetoed at `3,193.9 RPM`; `185_q1`
  `MAT_ROLLING` recovered while `183_q19`/`184_q4` stay rejected). Revisit if live staging
  or `1E`/`1B-dyn` ground-truth telemetry contradicts the `650 RPM` veto or `Hybrid` routing.
