# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 PiTrac contributors
"""Board v4 validated intrinsics importer through ConfigurationManager (Rev 3.1 §7 D4).

Enforces M5a provenance & acceptance gates:
- Requires `status == "validated"` (rejects `unmeasured` and `fitted`-only records).
- Requires pose-disjoint holdout `rms_px <= 0.5` native px.
- Verifies physical camera witness (`camera_role`, `i2c_bus`, `module_id`, `lens_id`).
- Stores a rollback snapshot in ConfigurationManager before replacing active intrinsics.
- Supports invalidation on camera refocus or physical module/lens swap.
"""

from __future__ import annotations

from contextlib import nullcontext
from functools import wraps
import hashlib
import json
import math
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, Optional
import uuid

MAX_HOLDOUT_RMS_PX = 0.50
MAX_WORLD_3D_RMS_MM = 3.0
MIN_STEREO_BASELINE_M = 0.02
EXPECTED_SENSOR_WIDTH = 1600
EXPECTED_SENSOR_HEIGHT = 1400


class CalibrationValidationError(ValueError):
    """Raised when a Board v4 calibration artifact fails validation gates."""


def _is_finite_number(val: Any) -> bool:
    try:
        return type(val) in (int, float) and math.isfinite(val)
    except OverflowError:  # JSON integers need not fit the floating-point camera model.
        return False


def _mint_calibration_revision(
    role: str,
    k_mat: list,
    dist: list,
    holdout_rms_px: float,
    witness: Dict[str, Any],
    source_sha256: str,
    imported_at: str,
    import_id: Optional[str],
) -> str:
    fields: Dict[str, Any] = {"role": role, "K": k_mat, "dist": dist, "witness": witness, "imported_at": imported_at}
    if import_id is not None:  # None selects the historical pre-nonce hash preimage.
        fields.update(holdout_rms_px=float(holdout_rms_px), source_sha256=source_sha256, import_id=import_id)
    body = json.dumps(fields, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(body).hexdigest()[:24]


def validate_v2_intrinsics_payload(
    payload: Dict[str, Any],
    *,
    expected_camera_role: Optional[str] = None,
    max_holdout_rms_px: float = MAX_HOLDOUT_RMS_PX,
    preserve_revision: bool = False,
) -> Dict[str, Any]:
    """Validate a Board v4 RAW12 ChArUco result.json payload strictly."""
    if not isinstance(payload, dict):
        raise CalibrationValidationError("Calibration payload must be a JSON object")

    status = str(payload.get("status", "")).strip().lower()
    if status != "validated":
        raise CalibrationValidationError(
            f"Calibration record status is '{status}' — only 'validated' records with pose-disjoint holdout "
            "may be imported (unmeasured / fitted-only records rejected)"
        )

    role = str(payload.get("camera_role", "")).upper()
    if role not in ("CAM0", "CAM1"):
        raise CalibrationValidationError(f"Invalid camera_role={role!r}; expected 'CAM0' or 'CAM1'")
    if expected_camera_role is not None and role != expected_camera_role.upper():
        raise CalibrationValidationError(
            f"Camera role mismatch: payload is '{role}', expected '{expected_camera_role.upper()}'"
        )

    clean_witness = normalize_physical_witness(payload.get("physical_witness"), "physical_witness")

    # Validate BOTH nested holdout_validation and top-level summary fields together.
    has_nested_holdout = "holdout_validation" in payload
    nested_rms_f: Optional[float] = None
    pose_disjoint_verified = False
    if has_nested_holdout:
        holdout = payload.get("holdout_validation")
        if not isinstance(holdout, dict):
            raise CalibrationValidationError("holdout_validation must be a JSON object")
        if "passed" in holdout and holdout.get("passed") is not True:
            raise CalibrationValidationError("holdout_validation.passed must be literal boolean true")
        if holdout.get("pose_disjoint") is not True:
            raise CalibrationValidationError("holdout_validation must have literal boolean pose_disjoint=true")
        pose_disjoint_verified = True
        nested_rms = holdout.get("rms_px")
        if not _is_finite_number(nested_rms):
            raise CalibrationValidationError("Invalid holdout_validation.rms_px")
        nested_rms_f = float(nested_rms)
        if nested_rms_f < 0.0:
            raise CalibrationValidationError(f"Holdout RMS {nested_rms_f:.4f} native px must be non-negative")
        if nested_rms_f > max_holdout_rms_px:
            raise CalibrationValidationError(
                f"Holdout RMS {nested_rms_f:.4f} native px exceeds release criterion <= {max_holdout_rms_px:.2f} px"
            )
        if "num_frames" in holdout and (type(holdout["num_frames"]) is not int or holdout["num_frames"] < 1):
            raise CalibrationValidationError("holdout_validation.num_frames must be a positive integer")
        if "max_frame_rms_px" in holdout:
            peak = holdout["max_frame_rms_px"]
            if not _is_finite_number(peak) or peak < 0.0 or peak + 1e-6 < nested_rms_f:
                raise CalibrationValidationError("Invalid or contradictory holdout_validation.max_frame_rms_px")
        if "limit_px" in holdout:
            limit_px = holdout.get("limit_px")
            if not _is_finite_number(limit_px) or float(limit_px) < 0.0 or nested_rms_f > float(limit_px):
                raise CalibrationValidationError("Holdout RMS does not satisfy its declared holdout_validation.limit_px")

    if "passed" in payload and payload.get("passed") is not True:
        raise CalibrationValidationError("Calibration payload passed flag must be literal boolean true")

    top_rms_f: Optional[float] = None
    if "holdout_rms_px" in payload:
        top_rms = payload.get("holdout_rms_px")
        if not _is_finite_number(top_rms):
            raise CalibrationValidationError("Invalid holdout_rms_px")
        top_rms_f = float(top_rms)
        if top_rms_f < 0.0:
            raise CalibrationValidationError(f"Holdout RMS {top_rms_f:.4f} native px must be non-negative")
        if top_rms_f > max_holdout_rms_px:
            raise CalibrationValidationError(
                f"Holdout RMS {top_rms_f:.4f} native px exceeds release criterion <= {max_holdout_rms_px:.2f} px"
            )

    if "pose_disjoint" in payload:
        if payload.get("pose_disjoint") is not True:
            raise CalibrationValidationError("Holdout validation must have literal boolean pose_disjoint=true")
        pose_disjoint_verified = True

    if nested_rms_f is not None and top_rms_f is not None:
        if abs(nested_rms_f - top_rms_f) > 1e-6:
            raise CalibrationValidationError(
                f"Contradictory holdout RMS: holdout_rms_px={top_rms_f:.6f} != "
                f"holdout_validation.rms_px={nested_rms_f:.6f}"
            )

    if not has_nested_holdout:
        if not (preserve_revision and top_rms_f is not None):
            raise CalibrationValidationError("Missing required pose-disjoint holdout_validation metrics")
    if not pose_disjoint_verified:
        raise CalibrationValidationError("Holdout validation must have literal boolean pose_disjoint=true")
    rms_f = nested_rms_f if nested_rms_f is not None else top_rms_f
    assert rms_f is not None

    img_size = payload.get("image_size")
    if img_size != [EXPECTED_SENSOR_WIDTH, EXPECTED_SENSOR_HEIGHT]:
        raise CalibrationValidationError(
            f"Unexpected native sensor image_size={img_size!r}; expected [{EXPECTED_SENSOR_WIDTH}, {EXPECTED_SENSOR_HEIGHT}]"
        )

    k_mat = payload.get("camera_matrix")
    dist = payload.get("dist_coeffs")
    if not (isinstance(k_mat, list) and len(k_mat) == 3 and all(isinstance(r, list) and len(r) == 3 for r in k_mat)):
        raise CalibrationValidationError("camera_matrix must be a 3x3 list")
    k_rows = []
    for row in k_mat:
        parsed_row = []
        for x in row:
            if not _is_finite_number(x):
                raise CalibrationValidationError("camera_matrix contains non-finite or non-numeric entry")
            parsed_row.append(float(x))
        k_rows.append(parsed_row)

    fx, fy = k_rows[0][0], k_rows[1][1]
    cx, cy = k_rows[0][2], k_rows[1][2]
    if not (fx > 0.0 and fy > 0.0):
        raise CalibrationValidationError("camera_matrix focal lengths must be finite positive numbers")
    if not (0.0 < cx < float(EXPECTED_SENSOR_WIDTH) and 0.0 < cy < float(EXPECTED_SENSOR_HEIGHT)):
        raise CalibrationValidationError(
            f"camera_matrix principal point ({cx}, {cy}) must be finite and within "
            f"(0, {EXPECTED_SENSOR_WIDTH}) x (0, {EXPECTED_SENSOR_HEIGHT})"
        )
    # The LM reconstructs K from just fx/fy/cx/cy; never certify a different projection.
    if k_rows[0][1] != 0.0 or k_rows[1][0] != 0.0:
        raise CalibrationValidationError("camera_matrix must have zero off-diagonal skew")
    if k_rows[2] != [0.0, 0.0, 1.0]:
        raise CalibrationValidationError("camera_matrix bottom row must be [0, 0, 1]")
    if not (isinstance(dist, list) and len(dist) in (4, 5) and all(_is_finite_number(v) for v in dist)):
        raise CalibrationValidationError(
            "dist_coeffs must contain 4 or 5 finite Brown-Conrady numeric coefficients (k1, k2, p1, p2[, k3])"
        )

    clean_dist = [float(x) for x in dist]
    source_sha256 = str(payload.get("source_sha256", ""))
    imported_at = (
        str(payload.get("imported_at") or "")
        if preserve_revision and payload.get("imported_at")
        else datetime.now(timezone.utc).isoformat()
    )
    raw_import_id = payload.get("import_id") if preserve_revision else None
    if preserve_revision and raw_import_id is not None and not isinstance(raw_import_id, str):
        raise CalibrationValidationError("import_id must be a string")
    import_id = (
        raw_import_id
        if preserve_revision and isinstance(raw_import_id, str)
        else ("" if preserve_revision else uuid.uuid4().hex)
    )
    revision_fields = (role, k_rows, clean_dist, rms_f, clean_witness, source_sha256, imported_at)
    revision = _mint_calibration_revision(*revision_fields, import_id)
    # A pre-nonce backup used the older preimage and its stereo stores that exact
    # revision. Preserve it only if we can reproduce it from the validated mono.
    # Keep the nonce field absent so a second restore selects the same format.
    if preserve_revision and "import_id" not in payload and payload.get("calibration_revision"):
        legacy = _mint_calibration_revision(*revision_fields, None)
        if legacy == payload["calibration_revision"]:
            revision, import_id = legacy, None

    return {
        "camera_role": role,
        "status": "validated",
        "pose_disjoint": True,
        "calibration_revision": revision,
        **({"import_id": import_id} if import_id is not None else {}),
        "image_size": list(img_size),
        "camera_matrix": k_rows,
        "dist_coeffs": clean_dist,
        "holdout_rms_px": rms_f,
        "physical_witness": clean_witness,
        "source_sha256": source_sha256,
        "imported_at": imported_at,
    }


def _save_calibration_updates_atomic(config_manager: Any, updates: Dict[str, Any]) -> None:
    batch_fn = getattr(config_manager, "set_calibration_batch", None)
    if callable(batch_fn):
        ok, msg = batch_fn(updates)
        if not ok:
            raise CalibrationValidationError(f"Atomic calibration update failed: {msg}")
        return
    for key, val in updates.items():
        config_manager.set_config(key, val)


def _locked_calibration_update(fn):
    @wraps(fn)
    def apply(config_manager, *args, **kwargs):
        # Keep active-revision reads and the write batch in one critical section.
        with getattr(config_manager, "_lock", nullcontext()):
            return fn(config_manager, *args, **kwargs)
    return apply


@_locked_calibration_update
def import_v2_intrinsics_through_config(
    config_manager: Any,
    camera_role: str,
    payload: Dict[str, Any],
) -> Dict[str, Any]:
    """Validate and atomically store Board v4 mono intrinsics while invalidating dependent stereo."""
    validated = validate_v2_intrinsics_payload(payload, expected_camera_role=camera_role, preserve_revision=False)
    role_key = validated["camera_role"].lower()
    active_key = f"gs_config.board_v4.calibration.{role_key}.intrinsics"
    prev_key = f"gs_config.board_v4.calibration.{role_key}.intrinsics_previous"
    stereo_key = "gs_config.board_v4.calibration.stereo"

    updates: Dict[str, Any] = {}
    previous = config_manager.get_config(active_key)
    if previous is not None:
        updates[prev_key] = previous
    updates[active_key] = validated

    # Changing either camera's mono intrinsics atomically invalidates dependent stereo calibration!
    stereo = config_manager.get_config(stereo_key)
    if isinstance(stereo, dict) and stereo.get("status") == "validated":
        inv_st = dict(stereo)
        inv_st["status"] = "invalidated"
        inv_st["invalidated_at"] = validated["imported_at"]
        inv_st["invalidation_reason"] = (
            f"{validated['camera_role']} mono intrinsics updated to revision {validated['calibration_revision']}"
        )
        updates[stereo_key] = inv_st

    _save_calibration_updates_atomic(config_manager, updates)
    return validated


@_locked_calibration_update
def invalidate_v2_intrinsics_on_change(
    config_manager: Any,
    camera_role: str,
    current_witness: Dict[str, Any],
) -> bool:
    """Atomically invalidate active calibration (and dependent stereo) if physical witness changed."""
    role_key = camera_role.lower()
    active_key = f"gs_config.board_v4.calibration.{role_key}.intrinsics"
    active = config_manager.get_config(active_key)
    if not isinstance(active, dict) or active.get("status") != "validated":
        return False
    stored = active.get("physical_witness") or {}
    changed = any(
        str(stored.get(k, "")) != str(current_witness.get(k, ""))
        for k in ("i2c_bus", "module_id", "lens_id", "focus_mark")
    )
    if changed:
        now_iso = datetime.now(timezone.utc).isoformat()
        invalidated = dict(active)
        invalidated["status"] = "invalidated"
        invalidated["invalidated_at"] = now_iso
        invalidated["invalidation_reason"] = "physical witness changed (refocus or camera/lens swap)"

        updates: Dict[str, Any] = {active_key: invalidated}
        # Changing either camera's focus/module/lens also invalidates stereo extrinsics atomically!
        stereo_key = "gs_config.board_v4.calibration.stereo"
        stereo = config_manager.get_config(stereo_key)
        if isinstance(stereo, dict) and stereo.get("status") == "validated":
            inv_st = dict(stereo)
            inv_st["status"] = "invalidated"
            inv_st["invalidated_at"] = now_iso
            inv_st["invalidation_reason"] = f"{camera_role.upper()} physical witness changed"
            updates[stereo_key] = inv_st

        _save_calibration_updates_atomic(config_manager, updates)
        return True
    return False


@_locked_calibration_update
def invalidate_all_v2_calibrations(config_manager: Any, reason: str) -> bool:
    """Atomically invalidate any active validated CAM0, CAM1, and stereo calibrations."""
    now_iso = datetime.now(timezone.utc).isoformat()
    updates: Dict[str, Any] = {}
    for key in (
        "gs_config.board_v4.calibration.cam0.intrinsics",
        "gs_config.board_v4.calibration.cam1.intrinsics",
        "gs_config.board_v4.calibration.stereo",
    ):
        cur = config_manager.get_config(key)
        if isinstance(cur, dict) and cur.get("status") == "validated":
            inv = dict(cur)
            inv["status"] = "invalidated"
            inv["invalidated_at"] = now_iso
            inv["invalidation_reason"] = reason
            updates[key] = inv
    if not updates:
        return False
    _save_calibration_updates_atomic(config_manager, updates)
    return True


def _validate_mat3_rotation(mat: Any, name: str) -> list:
    if not (isinstance(mat, list) and len(mat) == 3 and all(isinstance(r, list) and len(r) == 3 for r in mat)):
        raise CalibrationValidationError(f"{name} must be a 3x3 list")
    rows = []
    for row in mat:
        parsed_row = []
        for x in row:
            if not _is_finite_number(x):
                raise CalibrationValidationError(f"{name} contains non-finite or non-numeric value")
            parsed_row.append(float(x))
        rows.append(parsed_row)
    # Check R^T R ~= I and det(R) ~= +1 (proper right-handed rotation; Finding 16 tight 1e-3 gate)
    for i in range(3):
        for j in range(3):
            dot = sum(rows[k][i] * rows[k][j] for k in range(3))
            expected = 1.0 if i == j else 0.0
            if abs(dot - expected) > 1e-3:
                raise CalibrationValidationError(f"{name} is not orthonormal (R^T R [{i},{j}]={dot:.6f})")
    det = (
        rows[0][0] * (rows[1][1] * rows[2][2] - rows[1][2] * rows[2][1])
        - rows[0][1] * (rows[1][0] * rows[2][2] - rows[1][2] * rows[2][0])
        + rows[0][2] * (rows[1][0] * rows[2][1] - rows[1][1] * rows[2][0])
    )
    if not math.isfinite(det) or abs(det - 1.0) > 1e-3:
        raise CalibrationValidationError(f"{name} determinant {det:.6f} != +1 (improper rotation)")
    return rows


def _validate_vec3(vec: Any, name: str) -> list:
    if not (isinstance(vec, list) and len(vec) == 3):
        raise CalibrationValidationError(f"{name} must be a 3-element list")
    out = []
    for x in vec:
        if not _is_finite_number(x):
            raise CalibrationValidationError(f"{name} contains non-finite or non-numeric value")
        out.append(float(x))
    return out


def normalize_physical_witness(raw: Any, label: str) -> Dict[str, Any]:
    if not isinstance(raw, dict):
        raise CalibrationValidationError(f"{label} must be an object with i2c_bus, module_id, lens_id")
    raw_bus = raw.get("i2c_bus")
    if isinstance(raw_bus, str) and raw_bus.isascii() and raw_bus.isdecimal():
        try:
            raw_bus = int(raw_bus)
        except ValueError as exc:
            raise CalibrationValidationError(f"Invalid {label}.i2c_bus") from exc
    if type(raw_bus) is not int or raw_bus < 0:
        raise CalibrationValidationError(f"{label}.i2c_bus must be a non-negative integer")
    mod, lens, focus = raw.get("module_id"), raw.get("lens_id"), raw.get("focus_mark", "")
    if not all(isinstance(v, str) and v.strip() for v in (mod, lens)) or not isinstance(focus, str):
        raise CalibrationValidationError(f"Invalid {label} module_id, lens_id or focus_mark")
    return {"i2c_bus": raw_bus, "module_id": mod, "lens_id": lens, "focus_mark": focus}


def _compute_mono_intrinsics_digest(role: str, mono_record: Dict[str, Any]) -> str:
    """Compute canonical SHA-256 content digest for a validated mono calibration record."""
    witness = normalize_physical_witness(mono_record.get("physical_witness"), f"{role}.physical_witness")
    payload = {
        "camera_role": role.upper(),
        "camera_matrix": [[float(x) for x in row] for row in mono_record["camera_matrix"]],
        "dist_coeffs": [float(x) for x in mono_record["dist_coeffs"]],
        "physical_witness": witness,
    }
    return hashlib.sha256(json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")).hexdigest()


def _verify_stereo_mono_bindings(
    payload: Dict[str, Any],
    cam0: Dict[str, Any],
    cam1: Dict[str, Any],
    *,
    require_explicit_revisions: bool = False,
) -> Dict[str, Any]:
    """Verify stereo payload bindings & witnesses against active validated CAM0 and CAM1 intrinsics."""
    bindings: Dict[str, Any] = {}
    for role_key, mono in (("cam0", cam0), ("cam1", cam1)):
        role_upper = role_key.upper()
        active_rev = str(mono.get("calibration_revision") or "").strip()
        if not active_rev:
            raise CalibrationValidationError(
                f"Active {role_upper} intrinsics lack calibration_revision; re-import validated mono intrinsics first"
            )
        active_witness = normalize_physical_witness(mono.get("physical_witness"), f"{role_upper}.physical_witness")
        active_digest = _compute_mono_intrinsics_digest(role_upper, mono)

        req_rev = str(payload.get(f"{role_key}_calibration_revision") or "").strip()
        req_digest = str(payload.get(f"{role_key}_intrinsics_sha256") or "").strip().lower()

        if require_explicit_revisions:
            if req_rev != active_rev:
                raise CalibrationValidationError(
                    f"Stereo calibration {role_key}_calibration_revision={req_rev!r} does not match active {role_upper} revision {active_rev!r}"
                )
        elif not req_rev and not req_digest:
            raise CalibrationValidationError(
                f"Stereo payload missing verifiable {role_upper} input binding "
                f"({role_key}_calibration_revision or {role_key}_intrinsics_sha256); "
                "refusing to relabel onto current intrinsics"
            )

        if req_rev and req_rev != active_rev:
            raise CalibrationValidationError(
                f"Stereo payload {role_key}_calibration_revision={req_rev} does not match active {role_upper} revision {active_rev}"
            )
        if req_digest and req_digest != active_digest:
            raise CalibrationValidationError(
                f"Stereo payload {role_key}_intrinsics_sha256={req_digest} does not match active {role_upper} intrinsics digest {active_digest}"
            )

        witness_fields = (f"{role_key}_physical_witness", f"{role_key}_witness")
        if not req_digest and not any(field in payload for field in witness_fields):
            raise CalibrationValidationError(f"Stereo revision-only binding requires the {role_upper} physical witness")
        for w_field in witness_fields:
            if w_field in payload:
                supplied_w = normalize_physical_witness(payload[w_field], w_field)
                if supplied_w != active_witness:
                    raise CalibrationValidationError(
                        f"Stereo payload {w_field}={supplied_w} does not match active {role_upper} physical_witness={active_witness}"
                    )

        bindings[f"{role_key}_calibration_revision"] = active_rev
        bindings[f"{role_key}_intrinsics_sha256"] = active_digest
        bindings[f"{role_key}_physical_witness"] = active_witness

    return bindings


def validate_v2_stereo_payload(
    payload: Dict[str, Any],
    *,
    max_holdout_rms_px: float = MAX_HOLDOUT_RMS_PX,
    max_world_3d_rms_mm: float = MAX_WORLD_3D_RMS_MM,
    min_baseline_m: float = MIN_STEREO_BASELINE_M,
) -> Dict[str, Any]:
    """Validate Board v4 M6 stereo extrinsics + world registration payload fail-closed."""
    if not isinstance(payload, dict):
        raise CalibrationValidationError("Stereo payload must be a JSON object")

    status = str(payload.get("status", "")).strip().lower()
    if status != "validated":
        raise CalibrationValidationError(
            f"Stereo calibration status is '{status}' — only 'validated' stereo/world records may be imported"
        )

    # Validate BOTH top-level holdout summary and nested stereo_holdout_validation together.
    has_top_rms = "holdout_rms_px" in payload
    top_rms_f: Optional[float] = None
    if has_top_rms:
        top_rms = payload.get("holdout_rms_px")
        if not _is_finite_number(top_rms):
            raise CalibrationValidationError("Invalid stereo holdout_rms_px")
        top_rms_f = float(top_rms)
        if top_rms_f < 0.0 or top_rms_f > max_holdout_rms_px:
            raise CalibrationValidationError(
                f"Stereo holdout RMS {top_rms_f:.4f} px out of valid range [0, {max_holdout_rms_px:.2f}] px"
            )

    has_nested_shv = "stereo_holdout_validation" in payload
    nested_rms_f: Optional[float] = None
    nested_sampson_f: Optional[float] = None
    pose_disjoint_verified = False
    if has_nested_shv:
        shv = payload.get("stereo_holdout_validation")
        if not isinstance(shv, dict):
            raise CalibrationValidationError("stereo_holdout_validation must be a JSON object")
        if "passed" in shv and shv["passed"] is not True:
            raise CalibrationValidationError("stereo_holdout_validation.passed must be literal boolean true")
        if "metric_3d_rms_mm" in shv and (
            not _is_finite_number(shv["metric_3d_rms_mm"]) or shv["metric_3d_rms_mm"] < 0
        ):
            raise CalibrationValidationError("Invalid stereo_holdout_validation.metric_3d_rms_mm")
        if shv.get("pose_disjoint") is not True:
            raise CalibrationValidationError(
                "stereo_holdout_validation must have literal boolean pose_disjoint=true"
            )
        pose_disjoint_verified = True
        nested_rms = shv.get("rms_px")
        if not _is_finite_number(nested_rms):
            raise CalibrationValidationError("Missing or invalid stereo_holdout_validation.rms_px")
        nested_rms_f = float(nested_rms)
        if nested_rms_f < 0.0 or nested_rms_f > max_holdout_rms_px:
            raise CalibrationValidationError(
                f"stereo_holdout_validation.rms_px {nested_rms_f:.4f} px out of valid range [0, {max_holdout_rms_px:.2f}] px"
            )
        if "limit_px" in shv and (not _is_finite_number(shv["limit_px"]) or nested_rms_f > shv["limit_px"]):
            raise CalibrationValidationError("Stereo holdout RMS does not satisfy its stated limit_px")
        if "sampson_rms_px" in shv:
            if not _is_finite_number(shv.get("sampson_rms_px")) or float(shv["sampson_rms_px"]) < 0.0:
                raise CalibrationValidationError("Invalid stereo_holdout_validation.sampson_rms_px")
            nested_sampson_f = float(shv["sampson_rms_px"])

    if "pose_disjoint" in payload:
        if payload.get("pose_disjoint") is not True:
            raise CalibrationValidationError("Stereo payload must have literal boolean pose_disjoint=true")
        pose_disjoint_verified = True

    if not pose_disjoint_verified:
        raise CalibrationValidationError(
            "Missing explicit literal pose_disjoint=true stereo holdout attestation"
        )

    if top_rms_f is not None and nested_rms_f is not None:
        if abs(top_rms_f - nested_rms_f) > 1e-6:
            raise CalibrationValidationError(
                f"Contradictory stereo holdout RMS: holdout_rms_px={top_rms_f:.6f} != "
                f"stereo_holdout_validation.rms_px={nested_rms_f:.6f}"
            )
    holdout_rms_f = top_rms_f if top_rms_f is not None else nested_rms_f
    if holdout_rms_f is None:
        raise CalibrationValidationError("Missing or invalid stereo holdout_rms_px")

    # Validate BOTH top-level world metrics and nested world_registration / world_holdout_validation.
    has_top_world = "world_3d_rms_mm" in payload
    top_world_f: Optional[float] = None
    if has_top_world:
        tw = payload.get("world_3d_rms_mm")
        if not _is_finite_number(tw):
            raise CalibrationValidationError("Invalid world_3d_rms_mm")
        top_world_f = float(tw)
        if top_world_f < 0.0 or top_world_f > max_world_3d_rms_mm:
            raise CalibrationValidationError(
                f"World registration 3D RMS {top_world_f:.3f} mm out of valid range [0, {max_world_3d_rms_mm:.1f}] mm"
            )

    nested_world_f: Optional[float] = None
    nested_world_max_f: Optional[float] = None
    wr = {}
    if "world_registration" in payload:
        wr = payload.get("world_registration")
        if not isinstance(wr, dict):
            raise CalibrationValidationError("world_registration must be a JSON object")
        if "passed" in wr and wr.get("passed") is not True:
            raise CalibrationValidationError("world_registration.passed must be literal boolean true")
        if "world_3d_rms_mm" in wr:
            if not _is_finite_number(wr.get("world_3d_rms_mm")):
                raise CalibrationValidationError("Invalid world_registration.world_3d_rms_mm")
            nested_world_f = float(wr["world_3d_rms_mm"])
            if nested_world_f < 0.0 or nested_world_f > max_world_3d_rms_mm:
                raise CalibrationValidationError(
                    f"world_registration.world_3d_rms_mm {nested_world_f:.3f} mm out of valid range [0, {max_world_3d_rms_mm:.1f}] mm"
                )
        if "world_3d_max_mm" in wr:
            if not _is_finite_number(wr.get("world_3d_max_mm")) or float(wr["world_3d_max_mm"]) < 0.0:
                raise CalibrationValidationError("Invalid world_registration.world_3d_max_mm")
            nested_world_max_f = float(wr["world_3d_max_mm"])

    whv_rms = None
    whv = {}
    if "world_holdout_validation" in payload:
        whv = payload.get("world_holdout_validation")
        if not isinstance(whv, dict):
            raise CalibrationValidationError("world_holdout_validation must be a JSON object")
        if "pose_disjoint" in whv and whv.get("pose_disjoint") is not True:
            raise CalibrationValidationError("world_holdout_validation.pose_disjoint must be literal boolean true")
        if "passed" in whv and whv.get("passed") is not True:
            raise CalibrationValidationError("world_holdout_validation.passed must be literal boolean true")
        if "world_3d_rms_mm" in whv:
            if not _is_finite_number(whv["world_3d_rms_mm"]):
                raise CalibrationValidationError("Invalid world_holdout_validation.world_3d_rms_mm")
            whv_rms = float(whv["world_3d_rms_mm"])
            if whv_rms < 0.0 or whv_rms > max_world_3d_rms_mm:
                raise CalibrationValidationError(
                    f"world_holdout_validation.world_3d_rms_mm {whv_rms:.3f} mm out of valid range"
                )
        if "rms_px" in whv:
            if not _is_finite_number(whv["rms_px"]):
                raise CalibrationValidationError("Invalid world_holdout_validation.rms_px")
            whv_px = float(whv["rms_px"])
            if whv_px < 0.0 or whv_px > max_holdout_rms_px:
                raise CalibrationValidationError(
                    f"world_holdout_validation.rms_px {whv_px:.4f} px out of valid range"
                )

    if top_world_f is not None and nested_world_f is not None:
        if abs(top_world_f - nested_world_f) > 1e-6:
            raise CalibrationValidationError(
                f"Contradictory world_3d_rms_mm: top-level {top_world_f:.6f} != "
                f"world_registration.world_3d_rms_mm={nested_world_f:.6f}"
            )
    world_rms_f = top_world_f if top_world_f is not None else nested_world_f
    if world_rms_f is None:
        raise CalibrationValidationError("Missing or invalid world_3d_rms_mm")

    if whv_rms is not None and abs(world_rms_f - whv_rms) > 1e-6:
        raise CalibrationValidationError("Contradictory world_holdout_validation.world_3d_rms_mm")
    if "limit_mm" in wr and (not _is_finite_number(wr["limit_mm"]) or world_rms_f > wr["limit_mm"]):
        raise CalibrationValidationError("World registration RMS does not satisfy its stated limit_mm")

    has_top_sampson = "sampson_rms_px" in payload
    if has_top_sampson:
        if not _is_finite_number(payload.get("sampson_rms_px")) or float(payload["sampson_rms_px"]) < 0.0:
            raise CalibrationValidationError("Invalid sampson_rms_px")
        sampson_f = float(payload["sampson_rms_px"])
        if nested_sampson_f is not None and abs(sampson_f - nested_sampson_f) > 1e-6:
            raise CalibrationValidationError(
                f"Contradictory sampson_rms_px: top-level {sampson_f:.6f} != nested {nested_sampson_f:.6f}"
            )
    else:
        sampson_f = nested_sampson_f if nested_sampson_f is not None else 0.0

    has_top_world_max = "world_3d_max_mm" in payload
    if has_top_world_max:
        if not _is_finite_number(payload.get("world_3d_max_mm")) or float(payload["world_3d_max_mm"]) < 0.0:
            raise CalibrationValidationError("Invalid world_3d_max_mm")
        world_max_f = float(payload["world_3d_max_mm"])
        if nested_world_max_f is not None and abs(world_max_f - nested_world_max_f) > 1e-6:
            raise CalibrationValidationError(
                f"Contradictory world_3d_max_mm: top-level {world_max_f:.6f} != nested {nested_world_max_f:.6f}"
            )
    else:
        world_max_f = nested_world_max_f if nested_world_max_f is not None else world_rms_f

    if world_max_f + 1e-6 < world_rms_f:
        raise CalibrationValidationError("World registration maximum error is smaller than its RMS")
    if "world_3d_max_mm" in whv:
        peak = whv["world_3d_max_mm"]
        if not _is_finite_number(peak) or peak < 0 or abs(peak - world_max_f) > 1e-6:
            raise CalibrationValidationError("Contradictory world_holdout_validation.world_3d_max_mm")

    R_10 = _validate_mat3_rotation(payload.get("R_10"), "R_10")
    t_10 = _validate_vec3(payload.get("t_10"), "t_10")
    baseline_m = math.sqrt(sum(v * v for v in t_10))
    if baseline_m < min_baseline_m:
        raise CalibrationValidationError(
            f"Stereo baseline {baseline_m * 1000.0:.1f} mm is below minimum {min_baseline_m * 1000.0:.0f} mm"
        )
    if "baseline_m" in payload and payload.get("baseline_m") is not None:
        if not _is_finite_number(payload.get("baseline_m")):
            raise CalibrationValidationError("Invalid baseline_m")
        if abs(float(payload["baseline_m"]) - baseline_m) > 1e-3:
            raise CalibrationValidationError(
                f"Contradictory baseline_m={float(payload['baseline_m']):.6f} vs ||t_10||={baseline_m:.6f}"
            )

    R_world_from_cam0 = _validate_mat3_rotation(payload.get("R_world_from_cam0"), "R_world_from_cam0")
    t_world_cam0 = _validate_vec3(payload.get("t_world_cam0"), "t_world_cam0")

    for name, validator, summary in (
        ("R_world_from_cam0", _validate_mat3_rotation, R_world_from_cam0),
        ("t_world_cam0", _validate_vec3, t_world_cam0),
    ):
        if name in wr:
            nested = validator(wr[name], f"world_registration.{name}")
            if nested != summary:
                raise CalibrationValidationError(f"Contradictory world_registration.{name}")
    for name, top in (("method", "world_method"), ("board_placement", "board_placement")):
        if name in wr and top in payload and wr[name] != payload[top]:
            raise CalibrationValidationError(f"Contradictory world_registration.{name}")

    return {
        "status": "validated",
        "pose_disjoint": True,
        "baseline_m": float(baseline_m),
        "holdout_rms_px": float(holdout_rms_f),
        "sampson_rms_px": float(sampson_f),
        "world_3d_rms_mm": float(world_rms_f),
        "world_3d_max_mm": float(world_max_f),
        "board_placement": str(payload.get("board_placement", wr.get("board_placement", "vertical_facing_lm"))),
        "world_method": str(payload.get("world_method", wr.get("method", "stereo_kabsch"))),
        "R_10": R_10,
        "t_10": t_10,
        "R_world_from_cam0": R_world_from_cam0,
        "t_world_cam0": t_world_cam0,
        "source_sha256": str(payload.get("source_sha256", "")),
        "imported_at": datetime.now(timezone.utc).isoformat(),
    }


def is_v2_stereo_bound_to_active_mono(
    cam0: Any,
    cam1: Any,
    stereo: Any,
) -> bool:
    """Return True iff stereo is validated AND bound to both currently validated mono revisions."""
    if not (
        isinstance(cam0, dict)
        and cam0.get("status") == "validated"
        and isinstance(cam1, dict)
        and cam1.get("status") == "validated"
        and isinstance(stereo, dict)
        and stereo.get("status") == "validated"
    ):
        return False
    c0_rev = str(cam0.get("calibration_revision") or "").strip()
    c1_rev = str(cam1.get("calibration_revision") or "").strip()
    st_c0 = str(stereo.get("cam0_calibration_revision") or "").strip()
    st_c1 = str(stereo.get("cam1_calibration_revision") or "").strip()
    return bool(c0_rev and c1_rev and st_c0 == c0_rev and st_c1 == c1_rev)


@_locked_calibration_update
def import_v2_stereo_through_config(
    config_manager: Any,
    payload: Dict[str, Any],
    *,
    expected_stereo: Dict[str, Any] | None = None,
) -> Dict[str, Any]:
    """Validate and store Board v4 stereo extrinsics bound to BOTH active mono calibration revisions."""
    c0 = config_manager.get_config("gs_config.board_v4.calibration.cam0.intrinsics")
    c1 = config_manager.get_config("gs_config.board_v4.calibration.cam1.intrinsics")
    if not (isinstance(c0, dict) and c0.get("status") == "validated" and isinstance(c1, dict) and c1.get("status") == "validated"):
        raise CalibrationValidationError(
            "Both CAM0 and CAM1 intrinsics must be validated and imported before importing stereo extrinsics"
        )

    validated = validate_v2_stereo_payload(payload)
    bindings = _verify_stereo_mono_bindings(payload, c0, c1, require_explicit_revisions=False)
    validated.update(bindings)

    active_key = "gs_config.board_v4.calibration.stereo"
    prev_key = "gs_config.board_v4.calibration.stereo_previous"
    updates: Dict[str, Any] = {}
    previous = config_manager.get_config(active_key)
    if expected_stereo is not None:
        if previous != expected_stereo:
            raise CalibrationValidationError("Active stereo changed during world-only solve; retry with the current rig")
        for field in ("R_10", "t_10", "holdout_rms_px", "sampson_rms_px"):
            if validated[field] != expected_stereo.get(field):
                raise CalibrationValidationError(f"World-only solve changed rigid stereo field {field}")
    if previous is not None:
        updates[prev_key] = previous
    updates[active_key] = validated
    _save_calibration_updates_atomic(config_manager, updates)
    return validated


def validate_v2_calibration_tree_for_bulk_import(
    cal_tree: Any,
    skipped: Dict[str, str],
) -> Optional[Dict[str, Any]]:
    """Strictly validate a Board v4 calibration subtree during bulk ConfigurationManager.import_config()."""
    if not isinstance(cal_tree, dict):
        skipped["gs_config.board_v4.calibration"] = "Board v4 calibration tree must be an object"
        return None

    out: Dict[str, Any] = {}
    validated_monos: Dict[str, Dict[str, Any]] = {}

    for extra_key in sorted(set(cal_tree.keys()) - {"cam0", "cam1", "stereo", "stereo_previous"}):
        skipped[f"gs_config.board_v4.calibration.{extra_key}"] = (
            f"Unsupported Board v4 calibration section '{extra_key}'"
        )

    for role in ("cam0", "cam1"):
        role_node = cal_tree.get(role)
        if role_node is None:
            continue
        if not isinstance(role_node, dict):
            skipped[f"gs_config.board_v4.calibration.{role}"] = "Camera calibration section must be an object"
            continue
        for extra_role_key in sorted(set(role_node.keys()) - {"intrinsics", "intrinsics_previous"}):
            skipped[f"gs_config.board_v4.calibration.{role}.{extra_role_key}"] = (
                f"Unsupported Board v4 {role} calibration key '{extra_role_key}'"
            )
        role_out: Dict[str, Any] = {}
        intr = role_node.get("intrinsics")
        if intr is not None:
            if isinstance(intr, dict) and str(intr.get("status", "")).strip().lower() == "invalidated":
                role_out["intrinsics"] = dict(intr)
            else:
                try:
                    v = validate_v2_intrinsics_payload(intr, expected_camera_role=role.upper(), preserve_revision=True)
                except CalibrationValidationError as exc:
                    skipped[f"gs_config.board_v4.calibration.{role}.intrinsics"] = str(exc)
                else:
                    role_out["intrinsics"] = v
                    validated_monos[role] = v
        prev_intr = role_node.get("intrinsics_previous")
        if prev_intr is not None:
            if isinstance(prev_intr, dict) and str(prev_intr.get("status", "")).strip().lower() == "invalidated":
                role_out["intrinsics_previous"] = dict(prev_intr)
            else:
                try:
                    role_out["intrinsics_previous"] = validate_v2_intrinsics_payload(
                        prev_intr, expected_camera_role=role.upper(), preserve_revision=True
                    )
                except CalibrationValidationError as exc:
                    skipped[f"gs_config.board_v4.calibration.{role}.intrinsics_previous"] = str(exc)
        if role_out:
            out[role] = role_out

    stereo = cal_tree.get("stereo")
    if stereo is not None:
        if isinstance(stereo, dict) and str(stereo.get("status", "")).strip().lower() == "invalidated":
            out["stereo"] = dict(stereo)
        else:
            if "cam0" not in validated_monos or "cam1" not in validated_monos:
                skipped["gs_config.board_v4.calibration.stereo"] = (
                    "Validated CAM0 and CAM1 intrinsics are required before importing validated stereo calibration"
                )
            else:
                try:
                    st_v = validate_v2_stereo_payload(stereo)
                    bindings = _verify_stereo_mono_bindings(
                        stereo,
                        validated_monos["cam0"],
                        validated_monos["cam1"],
                        require_explicit_revisions=True,
                    )
                    st_v.update(bindings)
                    out["stereo"] = st_v
                except CalibrationValidationError as exc:
                    skipped["gs_config.board_v4.calibration.stereo"] = str(exc)

    prev_stereo = cal_tree.get("stereo_previous")
    if prev_stereo is not None:
        if isinstance(prev_stereo, dict) and str(prev_stereo.get("status", "")).strip().lower() == "invalidated":
            out["stereo_previous"] = dict(prev_stereo)
        else:
            try:
                out["stereo_previous"] = validate_v2_stereo_payload(prev_stereo)
            except CalibrationValidationError as exc:
                skipped["gs_config.board_v4.calibration.stereo_previous"] = str(exc)

    return out or None
