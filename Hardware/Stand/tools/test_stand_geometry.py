# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Unit tests for Hardware/Stand/tools/stand_geometry.py."""

from __future__ import annotations

import io
import math
from pathlib import Path
import sys
import tempfile
import unittest

import numpy as np

TOOLS_DIR = Path(__file__).resolve().parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
import stand_geometry  # noqa: E402


def _build_synthetic_step(
    parts: list[dict],
) -> str:
    """Build a minimal AP214 STEP assembly file with millimetre length units.

    Each part dict has:
      name: str
      parent: str (default "FullStand")
      origin: tuple[float, float, float] (optional; omitted if unresolved=True)
      z_axis: tuple[float, float, float] (default (0, 0, 1))
      x_axis: tuple[float, float, float] (default (1, 0, 0))
      unresolved: bool (default False) -- omits CDSR so placement cannot be resolved
    """
    lines = [
        "ISO-10303-21;",
        "HEADER;",
        "ENDSEC;",
        "DATA;",
        "#1 = ( LENGTH_UNIT ( ) NAMED_UNIT ( * ) SI_UNIT ( .MILLI., .METRE. ) );",
    ]
    next_id = 10

    def alloc() -> int:
        nonlocal next_id
        eid = next_id
        next_id += 1
        return eid

    def add_product(prod_name: str) -> tuple[int, int]:
        prod = alloc()
        pdf = alloc()
        pd = alloc()
        pds = alloc()
        rep = alloc()
        sdr = alloc()
        lines.append(f"#{prod} = PRODUCT ( '{prod_name}', '{prod_name}', '', ( ) ) ;")
        lines.append(f"#{pdf} = PRODUCT_DEFINITION_FORMATION ( 'ANY', '', #{prod} ) ;")
        lines.append(f"#{pd} = PRODUCT_DEFINITION ( 'design', '', #{pdf}, #1 ) ;")
        lines.append(f"#{pds} = PRODUCT_DEFINITION_SHAPE ( 'NONE', 'NONE', #{pd} ) ;")
        lines.append(f"#{rep} = SHAPE_REPRESENTATION ( '{prod_name}', ( ), #1 ) ;")
        lines.append(f"#{sdr} = SHAPE_DEFINITION_REPRESENTATION ( #{pds}, #{rep} ) ;")
        return pd, rep

    def add_axis(o: tuple[float, float, float], z: tuple[float, float, float], x: tuple[float, float, float]) -> int:
        pt = alloc()
        dz = alloc()
        dx = alloc()
        ax = alloc()
        lines.append(f"#{pt} = CARTESIAN_POINT ( 'NONE', ( {o[0]:.6f}, {o[1]:.6f}, {o[2]:.6f} ) ) ;")
        lines.append(f"#{dz} = DIRECTION ( 'NONE', ( {z[0]:.6f}, {z[1]:.6f}, {z[2]:.6f} ) ) ;")
        lines.append(f"#{dx} = DIRECTION ( 'NONE', ( {x[0]:.6f}, {x[1]:.6f}, {x[2]:.6f} ) ) ;")
        lines.append(f"#{ax} = AXIS2_PLACEMENT_3D ( 'NONE', #{pt}, #{dz}, #{dx} ) ;")
        return ax

    products: dict[str, tuple[int, int]] = {}
    products["FullStand"] = add_product("FullStand")
    for part in parts:
        if part["name"] not in products:
            products[part["name"]] = add_product(part["name"])

    for part in parts:
        parent_pd, parent_rep = products[part.get("parent", "FullStand")]
        child_pd, child_rep = products[part["name"]]
        nauo = alloc()
        pds = alloc()
        lines.append(
            f"#{nauo} = NEXT_ASSEMBLY_USAGE_OCCURRENCE ( '{part['name']}', '', '', #{parent_pd}, #{child_pd}, $ ) ;"
        )
        lines.append(f"#{pds} = PRODUCT_DEFINITION_SHAPE ( 'NONE', 'NONE', #{nauo} ) ;")
        if part.get("unresolved", False):
            continue
        ax_child = add_axis((0.0, 0.0, 0.0), (0.0, 0.0, 1.0), (1.0, 0.0, 0.0))
        ax_parent = add_axis(
            part.get("origin", (0.0, 0.0, 0.0)),
            part.get("z_axis", (0.0, 0.0, 1.0)),
            part.get("x_axis", (1.0, 0.0, 0.0)),
        )
        idt = alloc()
        rrwt = alloc()
        cdsr = alloc()
        lines.append(f"#{idt} = ITEM_DEFINED_TRANSFORMATION ( 'NONE', 'NONE', #{ax_child}, #{ax_parent} ) ;")
        lines.append(
            f"#{rrwt} = ( REPRESENTATION_RELATIONSHIP ( 'NONE', 'NONE', #{child_rep}, #{parent_rep} ) "
            f"REPRESENTATION_RELATIONSHIP_WITH_TRANSFORMATION ( #{idt} ) SHAPE_REPRESENTATION_RELATIONSHIP ( ) ) ;"
        )
        lines.append(f"#{cdsr} = CONTEXT_DEPENDENT_SHAPE_REPRESENTATION ( #{rrwt}, #{pds} ) ;")

    lines += ["ENDSEC;", "END-ISO-10303-21;"]
    return "\n".join(lines) + "\n"


def _minimal_stand_parts(*, cam1_shift_y: float = 0.0, unresolved_optional: bool = False, unresolved_cam: bool = False) -> list[dict]:
    """Construct a synthetic FullStand assembly matching reference_003 datums, with optional shifts/faults."""
    # Reference CAM0 pupil=(65, -368.8, 97.6) fwd=(0, 1, 0), CAM1 pupil=(65, -368.52, 333.5) fwd=(0, cos22, -sin22)
    # Place Mira220 modules with local +Z along forward vector and offset d=(0, 0, 14) mm from module origin.
    c22 = math.cos(math.radians(22.0))
    s22 = math.sin(math.radians(22.0))
    c16 = math.cos(math.radians(16.0))
    s16 = math.sin(math.radians(16.0))
    return [
        {"name": "Base_V2", "origin": (10.0, 20.0, 30.0)},
        {
            "name": "MIRA220_0",
            "origin": (10.0 + 65.0, 20.0 - 382.8, 30.0 + 97.6),
            "z_axis": (0.0, 1.0, 0.0),
            "x_axis": (1.0, 0.0, 0.0),
        },
        {
            "name": "MIRA220_1",
            "origin": (10.0 + 65.0, 20.0 - 368.52 - 14.0 * c22 + cam1_shift_y, 30.0 + 333.5 + 14.0 * s22),
            "z_axis": (0.0, c22, -s22),
            "x_axis": (1.0, 0.0, 0.0),
            "unresolved": unresolved_cam,
        },
        {
            "name": "IRLED_Board",
            "origin": (10.0 + 65.0, 20.0 - 372.34, 30.0 + 231.80),
            "z_axis": (0.0, c16, -s16),
            "x_axis": (1.0, 0.0, 0.0),
        },
        {
            "name": "VSMA10850X01",
            "parent": "IRLED_Board",
            "origin": (0.0, 0.0, 0.0),
        },
        {
            "name": "CADmodel_V2",
            "origin": (10.0 + 31.5, 20.0 - 420.65, 30.0 + 290.0),
            "z_axis": (0.0, 1.0, 0.0),
            "x_axis": (1.0, 0.0, 0.0),
        },
        {
            "name": "Lens_LED_0",
            "origin": (10.0 + 65.0, 20.0 - 400.0, 30.0 + 143.5),
            "unresolved": unresolved_optional,
        },
    ]


class StandGeometryTests(unittest.TestCase):
    def test_unresolved_placement_is_never_substituted_with_eye4(self) -> None:
        parts = _minimal_stand_parts(unresolved_optional=True)
        with tempfile.TemporaryDirectory() as td:
            step = Path(td) / "stand.step"
            step.write_text(_build_synthetic_step(parts), encoding="utf-8")

            occ = stand_geometry.read_tree(step)
            lens = [o for o in occ if o["product"] == "Lens_LED_0"]
            self.assertEqual(len(lens), 1)
            self.assertFalse(lens[0]["resolved"])
            self.assertIsNone(lens[0]["T"])

            with self.assertRaisesRegex(ValueError, "unresolved STEP placement"):
                stand_geometry.read_tree(step, strict=True)

            # Non-critical optional part with unresolved placement is marked UNAVAILABLE in output
            buf = io.StringIO()
            res = stand_geometry.analyze_stand(step, stream=buf)
            output = buf.getvalue()
            self.assertIn("UNAVAILABLE (unresolved STEP placement)", output)
            self.assertIn("Lens_LED_0", res["unresolved"])
            self.assertIn(("Lens_LED_0", None), res["other_parts"])

    def test_unresolved_required_part_fails_closed(self) -> None:
        parts = _minimal_stand_parts(unresolved_cam=True)
        with tempfile.TemporaryDirectory() as td:
            step = Path(td) / "stand_bad_cam.step"
            step.write_text(_build_synthetic_step(parts), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "unresolved STEP placement for Mira220"):
                stand_geometry.analyze_stand(step, stream=io.StringIO())

    def test_unresolved_parent_propagates_to_children_and_fails(self) -> None:
        parts = _minimal_stand_parts()
        for p in parts:
            if p["name"] == "IRLED_Board":
                p["unresolved"] = True
        with tempfile.TemporaryDirectory() as td:
            step = Path(td) / "stand_bad_strobe.step"
            step.write_text(_build_synthetic_step(parts), encoding="utf-8")
            occ = stand_geometry.read_tree(step)
            by_name = {o["product"]: o for o in occ}
            self.assertFalse(by_name["IRLED_Board"]["resolved"])
            self.assertIsNone(by_name["IRLED_Board"]["T"])
            self.assertFalse(by_name["VSMA10850X01"]["resolved"])
            self.assertIsNone(by_name["VSMA10850X01"]["T"])
            with self.assertRaisesRegex(ValueError, "unresolved STEP placement for required part IRLED_Board"):
                stand_geometry.analyze_stand(step, stream=io.StringIO())

    def test_pupil_to_ball_distance_uses_fitted_pupil_not_reference_datum(self) -> None:
        # Shift CAM1 by -80 mm along Y so the fitted CAM1 pupil disagrees measurably with reference_003.
        parts = _minimal_stand_parts(cam1_shift_y=-80.0)
        with tempfile.TemporaryDirectory() as td:
            step = Path(td) / "stand_shifted.step"
            step.write_text(_build_synthetic_step(parts), encoding="utf-8")
            buf = io.StringIO()
            res = stand_geometry.analyze_stand(step, mat_mm=36.0, stream=buf)
            ball_mat = np.array([0.0, 0.0, 36.0 + stand_geometry.BALL_R])
            ref = stand_geometry.reference_datums(stand_geometry.DATUMS)

            for cam_name in ("CAM0", "CAM1"):
                fitted_dist = float(np.linalg.norm(res["fitted_pupils"][cam_name] - ball_mat))
                ref_dist = float(np.linalg.norm(ref[(cam_name, "PUPIL")]["p"] - ball_mat))
                self.assertAlmostEqual(res["pupil_to_ball_mm"][cam_name], fitted_dist, places=6)
                self.assertIn(f"{cam_name} pupil -> ball on the mat: {fitted_dist:.1f} mm", buf.getvalue())
                # Prove the test actually distinguished fitted pupil distance from reference datum distance!
                self.assertGreater(abs(fitted_dist - ref_dist), 10.0)


if __name__ == "__main__":
    unittest.main()
