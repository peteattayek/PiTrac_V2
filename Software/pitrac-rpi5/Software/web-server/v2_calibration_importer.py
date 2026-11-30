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

import json
import math
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, Optional

MAX_HOLDOUT_RMS_PX = 0.50
EXPECTED_SENSOR_WIDTH = 1600
EXPECTED_SENSOR_HEIGHT = 1400


class CalibrationValidationError(ValueError):
    """Raised when a Board v4 calibration artifact fails validation gates."""


def validate_v2_intrinsics_payload(
    payload: Dict[str, Any],
    *,
    expected_camera_role: Optional[str] = None,
    max_holdout_rms_px: float = MAX_HOLDOUT_RMS_PX,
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

    witness = payload.get("physical_witness")
    if not isinstance(witness, dict):
        raise CalibrationValidationError("Missing required physical_witness {i2c_bus, module_id, lens_id}")
    for key in ("i2c_bus", "module_id", "lens_id"):
        if witness.get(key) in (None, ""):
            raise CalibrationValidationError(f"physical_witness missing required field '{key}'")

    holdout = payload.get("holdout_validation")
    if not isinstance(holdout, dict):
        raise CalibrationValidationError("Missing required pose-disjoint holdout_validation metrics")
    rms_px = holdout.get("rms_px")
    if rms_px is None or not isinstance(rms_px, (int, float)) or not math.isfinite(rms_px):
        raise CalibrationValidationError("Invalid holdout_validation.rms_px")
    if float(rms_px) > max_holdout_rms_px:
        raise CalibrationValidationError(
            f"Holdout RMS {rms_px:.4f} native px exceeds release criterion <= {max_holdout_rms_px:.2f} px"
        )
    if not holdout.get("pose_disjoint", False):
        raise CalibrationValidationError("Holdout validation must be pose-disjoint")

    img_size = payload.get("image_size")
    if img_size != [EXPECTED_SENSOR_WIDTH, EXPECTED_SENSOR_HEIGHT]:
        raise CalibrationValidationError(
            f"Unexpected native sensor image_size={img_size!r}; expected [{EXPECTED_SENSOR_WIDTH}, {EXPECTED_SENSOR_HEIGHT}]"
        )

    k_mat = payload.get("camera_matrix")
    dist = payload.get("dist_coeffs")
    if not (isinstance(k_mat, list) and len(k_mat) == 3 and all(isinstance(r, list) and len(r) == 3 for r in k_mat)):
        raise CalibrationValidationError("camera_matrix must be a 3x3 list")
    fx, fy = float(k_mat[0][0]), float(k_mat[1][1])
    if not (math.isfinite(fx) and math.isfinite(fy) and fx > 0 and fy > 0):
        raise CalibrationValidationError("camera_matrix focal lengths must be finite positive numbers")
    if not (isinstance(dist, list) and len(dist) >= 4 and all(isinstance(v, (int, float)) and math.isfinite(v) for v in dist)):
        raise CalibrationValidationError("dist_coeffs must contain at least 4 finite coefficients")

    return {
        "camera_role": role,
        "status": "validated",
        "image_size": list(img_size),
        "camera_matrix": [[float(x) for x in row] for row in k_mat],
        "dist_coeffs": [float(x) for x in dist],
        "holdout_rms_px": float(rms_px),
        "physical_witness": {
            "i2c_bus": int(witness["i2c_bus"]),
            "module_id": str(witness["module_id"]),
            "lens_id": str(witness["lens_id"]),
            "focus_mark": str(witness.get("focus_mark", "")),
        },
        "source_sha256": str(payload.get("source_sha256", "")),
        "imported_at": datetime.now(timezone.utc).isoformat(),
    }


def import_v2_intrinsics_through_config(
    config_manager: Any,
    camera_role: str,
    payload: Dict[str, Any],
) -> Dict[str, Any]:
    """Validate and store Board v4 intrinsics through ConfigurationManager with rollback snapshot."""
    validated = validate_v2_intrinsics_payload(payload, expected_camera_role=camera_role)
    role_key = validated["camera_role"].lower()
    active_key = f"gs_config.board_v4.calibration.{role_key}.intrinsics"
    prev_key = f"gs_config.board_v4.calibration.{role_key}.intrinsics_previous"

    previous = config_manager.get_config(active_key)
    if previous is not None:
        config_manager.set_config(prev_key, previous)
    config_manager.set_config(active_key, validated)
    return validated


def invalidate_v2_intrinsics_on_change(
    config_manager: Any,
    camera_role: str,
    current_witness: Dict[str, Any],
) -> bool:
    """Invalidate active calibration if physical camera witness (bus/module/lens/focus) changed."""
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
        invalidated = dict(active)
        invalidated["status"] = "invalidated"
        invalidated["invalidated_at"] = datetime.now(timezone.utc).isoformat()
        invalidated["invalidation_reason"] = "physical witness changed (refocus or camera/lens swap)"
        config_manager.set_config(active_key, invalidated)
        return True
    return False
