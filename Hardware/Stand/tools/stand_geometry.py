# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Where the built stand's parts are, relative to the ball.

Reads the SolidWorks assembly STEP of the stand (text parse of its product tree and
placements; no CAD kernel needed), the V2 board's .kicad_pcb, and the optimizer's
reference datums (reference_003/COMPONENT_DATUMS_MM.csv). Prints every key position
in the RH ball frame, the checks that tie the assembly to that frame, and the
impact-sound and first-flash timings that follow from the geometry.

RH ball frame (the optimizer's RH floor frame, Hardware/Stand/README.md section 1):
  origin on the floor under the ball; +X downrange; +Y from the stand towards the
  ball; +Z up. Floor Z = 0, mat top Z = --mat-mm (36 in the design).

Usage (from the repo root):
  python Hardware/Stand/tools/stand_geometry.py --step <FullStand.STEP> [--csv out.csv]

Defaults find the board and datums in this repo. The assembly frame is registered by
the origin of --frame-part (default Base_V2): the printed parts were drawn in the RH
floor frame of reference_003, so that part's origin IS the RH origin.
"""
import argparse
import csv
import math
import re
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
STAND = HERE.parent
REPO = STAND.parents[1]
PCB = REPO / 'Hardware/The_One_Board_To_Rule_Them_All/The_One_Board_To_Rule_Them_All.kicad_pcb'
DATUMS = STAND / 'reference_003/COMPONENT_DATUMS_MM.csv'

BALL_D = 42.67
BALL_R = BALL_D / 2

# ---------------------------------------------------------------------------
# STEP AP214 product tree
# ---------------------------------------------------------------------------
HEAD = re.compile(r'#(\d+)\s*=\s*(\(?)\s*([A-Z0-9_]+)')
REF = re.compile(r'#(\d+)')
STR = re.compile(r"'((?:[^']|'')*)'")
NUM = re.compile(r'\(\s*([-0-9.Ee+]+)\s*,\s*([-0-9.Ee+]+)\s*,\s*([-0-9.Ee+]+)\s*\)')
KEEP = ('PRODUCT', 'PRODUCT_DEFINITION_FORMATION', 'PRODUCT_DEFINITION_FORMATION_WITH_SPECIFIED_SOURCE',
        'PRODUCT_DEFINITION', 'NEXT_ASSEMBLY_USAGE_OCCURRENCE', 'PRODUCT_DEFINITION_SHAPE',
        'SHAPE_DEFINITION_REPRESENTATION', 'CONTEXT_DEPENDENT_SHAPE_REPRESENTATION',
        'ITEM_DEFINED_TRANSFORMATION')


def step_records(path):
    buf = []
    with open(path, 'r', encoding='latin-1') as f:
        for line in f:
            buf.append(line)
            if line.rstrip().endswith(';'):
                yield ''.join(buf)
                buf = []


def ids(rec):
    return [int(r) for r in REF.findall(rec)[1:]]


def read_tree(path, *, strict=False):
    """Return occurrences as dicts: product, parent (index or None), T (4x4 or None), resolved (bool).

    Unresolved STEP placements are marked resolved=False with T=None instead of
    substituting np.eye(4). Pass strict=True to raise ValueError on any unresolved placement.
    """
    ents, rrwt, units = {}, {}, set()
    for rec in step_records(path):
        if 'LENGTH_UNIT' in rec:
            units.add('MILLI' if '.MILLI.' in rec else rec.strip())
        m = HEAD.match(rec.lstrip())
        if not m:
            continue
        eid, kind = int(m.group(1)), m.group(3)
        if m.group(2) and 'REPRESENTATION_RELATIONSHIP_WITH_TRANSFORMATION' in rec:
            rr_m = re.search(r'REPRESENTATION_RELATIONSHIP\s*\(([^)]*)\)', rec)
            wt_m = re.search(r'WITH_TRANSFORMATION\s*\(([^)]*)\)', rec)
            if rr_m and wt_m:
                rr_refs = [int(x) for x in REF.findall(rr_m.group(1))]
                wt_refs = [int(x) for x in REF.findall(wt_m.group(1))]
                if len(rr_refs) >= 2 and len(wt_refs) >= 1:
                    rrwt[eid] = (rr_refs[0], rr_refs[1], wt_refs[0])
        elif kind in KEEP:
            ents[eid] = (kind, rec)
    if units != {'MILLI'}:
        raise ValueError(f'{path}: expected millimetre length units, found {units}')
    need_ax = {a for k, r in ents.values() if k == 'ITEM_DEFINED_TRANSFORMATION' for a in ids(r)}
    ax, need_v = {}, set()
    for rec in step_records(path):
        m = HEAD.match(rec.lstrip())
        if m and int(m.group(1)) in need_ax:
            ax[int(m.group(1))] = ids(rec)
            need_v.update(ids(rec))
    vec = {}
    for rec in step_records(path):
        m = HEAD.match(rec.lstrip())
        if m and int(m.group(1)) in need_v:
            nm = NUM.search(rec)
            if nm:
                vec[int(m.group(1))] = np.array([float(v) for v in nm.groups()])

    def placement(aid):
        if aid not in ax or len(ax[aid]) < 3:
            raise ValueError(f'STEP axis placement #{aid} is missing direction/origin references')
        refs = ax[aid][:3]
        if any(r not in vec for r in refs):
            raise ValueError(f'STEP axis placement #{aid} references unresolved coordinates')
        o, z, x = (vec[r] for r in refs)
        zn = float(np.linalg.norm(z))
        if not math.isfinite(zn) or zn < 1e-12:
            raise ValueError(f'STEP axis placement #{aid} has degenerate Z axis')
        z = z / zn
        x = x - z * (x @ z)
        xn = float(np.linalg.norm(x))
        if not math.isfinite(xn) or xn < 1e-12:
            raise ValueError(f'STEP axis placement #{aid} has degenerate X axis')
        x = x / xn
        t = np.eye(4)
        t[:3, 0], t[:3, 1], t[:3, 2], t[:3, 3] = x, np.cross(z, x), z, o
        return t

    name = {e: STR.findall(r)[0] for e, (k, r) in ents.items() if k == 'PRODUCT'}
    pdf = {e: ids(r)[0] for e, (k, r) in ents.items() if k.startswith('PRODUCT_DEFINITION_FORMATION')}
    pd = {e: name[pdf[ids(r)[0]]] for e, (k, r) in ents.items() if k == 'PRODUCT_DEFINITION'}
    pds = {e: ids(r)[0] for e, (k, r) in ents.items() if k == 'PRODUCT_DEFINITION_SHAPE'}
    rep_pd = {}
    for e, (k, r) in ents.items():
        if k == 'SHAPE_DEFINITION_REPRESENTATION':
            p, rep = ids(r)[:2]
            if pds.get(p) in pd:
                rep_pd[rep] = pds[p]
    nauo = {e: dict(parent=ids(r)[0], child=ids(r)[1]) for e, (k, r) in ents.items()
            if k == 'NEXT_ASSEMBLY_USAGE_OCCURRENCE'}
    local = {}
    for e, (k, r) in ents.items():
        if k != 'CONTEXT_DEPENDENT_SHAPE_REPRESENTATION':
            continue
        rel, p = ids(r)[:2]
        n = pds.get(p)
        if n not in nauo or rel not in rrwt:
            continue
        r1, r2, idt = rrwt[rel]
        if idt not in ents or ents[idt][0] != 'ITEM_DEFINED_TRANSFORMATION':
            continue
        idt_axes = ids(ents[idt][1])
        if len(idt_axes) < 2:
            continue
        a1, a2 = idt_axes[:2]
        try:
            p1, p2 = placement(a1), placement(a2)
        except ValueError:
            continue
        child_pd = nauo[n]['child']
        if rep_pd.get(r2) == child_pd:                   # rep_1 is the parent
            local[n] = p1 @ np.linalg.inv(p2)
        elif rep_pd.get(r1) == child_pd:                 # rep_1 is the child (SolidWorks)
            local[n] = p2 @ np.linalg.inv(p1)
    kids = {}
    for n, v in nauo.items():
        kids.setdefault(v['parent'], []).append(n)
    roots = [p for p in pd if p not in {v['child'] for v in nauo.values()}]
    occ = []
    unresolved = []

    def walk(p, t, parent):
        for n in kids.get(p, []):
            prod = pd[nauo[n]['child']]
            if t is not None and n in local:
                tc = t @ local[n]
                is_resolved = True
            else:
                tc = None
                is_resolved = False
                unresolved.append(prod)
            occ.append(dict(product=prod, parent=parent, T=tc, resolved=is_resolved))
            walk(nauo[n]['child'], tc, len(occ) - 1)

    for r in roots:
        walk(r, np.eye(4), None)
    if strict and unresolved:
        raise ValueError(f'{path}: unresolved STEP placement(s) for: {", ".join(unresolved)}')
    return occ


# ---------------------------------------------------------------------------
# KiCad footprints (board coordinates, mm; KiCad +Y points down the page)
# ---------------------------------------------------------------------------
def footprints(path):
    text = Path(path).read_text(encoding='utf-8')
    starts = [m.start() for m in re.finditer(r'\(footprint "', text)] + [len(text)]
    out = {}
    for a, b in zip(starts, starts[1:]):
        block = text[a:b]
        at = re.search(r'\(at ([-0-9.]+) ([-0-9.]+)', block)
        ref = re.search(r'\(property "Reference" "([^"]+)"', block)
        if at and ref:
            out[ref.group(1)] = (float(at.group(1)), float(at.group(2)))
    return out


def reference_datums(path):
    rows = {}
    with open(path, newline='', encoding='utf-8') as f:
        for r in csv.DictReader(f):
            if r['frame'] == 'RH':
                rows[(r['component'], r['datum'])] = dict(
                    p=np.array([float(r[k]) for k in ('x_mm', 'y_mm', 'z_mm')]),
                    fwd=np.array([float(r[k]) for k in ('forward_x', 'forward_y', 'forward_z')]))
    return rows


def pitch_deg(axis):
    return math.degrees(math.asin(max(-1., min(1., axis[2]))))


def fmt(p):
    return '(' + ', '.join(f'{v:8.2f}' for v in p) + ')'


def analyze_stand(
    step_path,
    *,
    pcb_path=PCB,
    datums_path=DATUMS,
    frame_part='Base_V2',
    mat_mm=36.0,
    sound_mps=343.0,
    board_face_mm=1.6,
    csv_path=None,
    stream=None,
):
    """Compute stand geometry in the RH ball frame; raises ValueError on missing/unresolved critical parts."""
    if stream is None:
        stream = sys.stdout

    def emit(line=''):
        print(line, file=stream)

    occ = read_tree(step_path)
    unresolved_all = [o['product'] for o in occ if not o.get('resolved', o['T'] is not None)]
    top = [o for o in occ if o['parent'] is None]
    frame = [o for o in top if o['product'] == frame_part]
    if len(frame) != 1 or frame[0]['T'] is None or not np.allclose(frame[0]['T'][:3, :3], np.eye(3), atol=1e-9):
        raise ValueError(f'need exactly one resolved, unrotated {frame_part} at the top level')
    off = frame[0]['T'][:3, 3]
    same = [o['product'] for o in top if o['T'] is not None and np.allclose(o['T'], frame[0]['T'], atol=1e-6)]
    emit(f'Assembly -> RH: subtract {fmt(off)} mm (origin of {frame_part}).')
    emit(f'  Printed parts sharing that placement: {", ".join(same)}')
    if unresolved_all:
        emit(f'  WARNING: {len(unresolved_all)} occurrence(s) have unresolved STEP placements (marked unavailable): '
             + ', '.join(unresolved_all))

    def rh(o):
        if o['T'] is None:
            raise ValueError(f'unresolved STEP placement for {o["product"]}')
        return o['T'][:3, 3] - off

    def one(prefix):
        hits = [o for o in top if o['product'].startswith(prefix)]
        if len(hits) != 1:
            raise ValueError(f'expected one top-level {prefix}*, found {len(hits)}')
        if hits[0]['T'] is None:
            raise ValueError(f'unresolved STEP placement for required part {hits[0]["product"]}')
        return hits[0]

    ref = reference_datums(datums_path)
    out = []   # (name, xyz, note)

    # Cameras: Mira220 modules; local +Z is the optical axis.
    cams_raw = [o for o in top if o['product'].startswith('MIRA220')]
    if len(cams_raw) != 2:
        raise ValueError(f'expected two Mira220 modules, found {len(cams_raw)}')
    if any(c['T'] is None for c in cams_raw):
        raise ValueError('unresolved STEP placement for Mira220 camera module')
    cams = sorted(cams_raw, key=lambda o: o['T'][2, 3])
    targets = [ref[('CAM0', 'PUPIL')]['p'], ref[('CAM1', 'PUPIL')]['p']]
    lhs = np.vstack([c['T'][:3, :3] for c in cams])
    rhs = np.concatenate([t - rh(c) for c, t in zip(cams, targets)])
    d, *_ = np.linalg.lstsq(lhs, rhs, rcond=None)
    emit('\nCameras (pupil = module origin + R * d, d fitted to both reference pupils at once):')
    emit(f'  module-local pupil offset d = {fmt(d)} mm')
    fitted_pupils = {}
    for name, c, t in zip(('CAM0', 'CAM1'), cams, targets):
        pupil = rh(c) + c['T'][:3, :3] @ d
        fitted_pupils[name] = pupil
        axis = c['T'][:3, 2]
        dot = max(-1.0, min(1.0, float(axis @ ref[(name, 'PUPIL')]['fwd'])))
        ang = math.degrees(math.acos(dot))
        emit(f'  {name}: pupil {fmt(pupil)}  pitch {pitch_deg(axis):+6.2f} deg  '
             f'| miss vs reference {np.linalg.norm(pupil - t):.3f} mm, axis {ang:.3f} deg')
        out.append((f'{name} pupil', pupil, f'pitch {pitch_deg(axis):+.2f} deg; fitted, see README'))

    # Strobe: IR LED board; centroid of its LED parts against the reference strobe axis.
    led_board = one('IRLED')
    k = occ.index(led_board)
    led_occs = [o for o in occ if o['parent'] == k and o['product'].startswith('VSMA')]
    if not led_occs:
        raise ValueError('expected at least one VSMA* LED under IRLED board')
    if any(o['T'] is None for o in led_occs):
        raise ValueError('unresolved STEP placement for strobe VSMA LED')
    leds = [rh(o) for o in led_occs]
    s_ref = ref[('STROBE', 'SOURCE_ANCHOR')]
    cen = np.mean(leds, axis=0)
    along = (cen - s_ref['p']) @ s_ref['fwd']
    off_axis = np.linalg.norm(cen - s_ref['p'] - along * s_ref['fwd'])
    axis = led_board['T'][:3, 2]
    emit(f'\nStrobe: {len(leds)} LEDs, centroid of their part origins {fmt(cen)}, board pitch {pitch_deg(axis):+.2f} deg')
    emit(f'  vs reference strobe axis: {along:+.2f} mm along it, {off_axis:.2f} mm off it')
    out.append(('strobe LED centroid', cen, f'pitch {pitch_deg(axis):+.2f} deg; {len(leds)} LED part origins'))

    # V2 board: KiCad page origin; board +X -> CADmodel x-axis, KiCad +Y -> -(CADmodel y-axis).
    board = one('CADmodel')
    bx, bz = board['T'][:3, 0], board['T'][:3, 2]
    by = np.cross(bz, bx)
    fp = footprints(pcb_path)

    def on_board(r):
        x, y = fp[r]
        return rh(board) + bx * x - by * y + bz * board_face_mm

    m2 = [rh(o) for o in top if o['product'].startswith('Standoff_M2_') and o['T'] is not None]
    miss = []
    for h in ('H1', 'H2', 'H7', 'H8'):
        p = on_board(h)
        if m2:
            q = min(m2, key=lambda s: np.linalg.norm((s - p) - ((s - p) @ bz) * bz))
            miss.append(np.linalg.norm((q - p) - ((q - p) @ bz) * bz))
    emit(f'\nV2 board: normal {fmt(bz)}; component face at Y = {on_board("U16")[1]:.2f} mm (+-1)')
    emit('  M2 holes H1/H2/H7/H8 vs nearest M2 standoff, in the board plane: '
         + ', '.join(f'{v:.2f}' for v in miss) + ' mm')
    for r, label in (('D11', 'beam LED D11'), ('D12', 'photodiode D12 (36 V)'), ('U16', 'mic U16')):
        p = on_board(r)
        emit(f'  {label:<22} {fmt(p)}')
        out.append((label, p, f'KiCad {fp[r]}'))
    t_ref = ref[('TRIGGER', 'SOURCE_ANCHOR')]['p']
    emit(f'  reference trigger anchor {fmt(t_ref)}; D11 - anchor = {fmt(on_board("D11") - t_ref)}')

    emit('\nOther parts (occurrence origins, not centres):')
    other_parts = []
    for prefix in ('Lens_LED', 'Lens_Photodiode', 'rpi', 'LRS', '141_'):
        hits = [o for o in top if o['product'].startswith(prefix)]
        for o in hits:
            if o['T'] is None:
                emit(f'  {o["product"][:30]:<30} UNAVAILABLE (unresolved STEP placement)')
                other_parts.append((o['product'], None))
            else:
                pos = rh(o)
                emit(f'  {o["product"][:30]:<30} {fmt(pos)}')
                other_parts.append((o['product'], pos))

    # Distances and timing.
    ball = {'ball on the mat': np.array([0.0, 0.0, mat_mm + BALL_R]),
            'ball on a 40 mm-centre tee': np.array([0.0, 0.0, mat_mm + 40.0])}
    mic = on_board('U16')
    emit(f'\nDistances (mat top Z = {mat_mm:g} mm):')
    for label, b in ball.items():
        dm = np.linalg.norm(mic - b)
        emit(f'  mic U16 -> {label}: {dm:.1f} mm, sound {dm / sound_mps:.3f} ms at {sound_mps:g} m/s')
    pupil_to_ball_mm = {}
    for name in ('CAM0', 'CAM1'):
        p = fitted_pupils[name]
        dist_mm = float(np.linalg.norm(p - ball['ball on the mat']))
        pupil_to_ball_mm[name] = dist_mm
        emit(f'  {name} pupil -> ball on the mat: {dist_mm:.1f} mm')
    sheet_x = t_ref[0]
    emit(f'  light-sheet plane X = {sheet_x:.1f} mm (trigger rod plane); ball centre starts at X = 0')

    if csv_path:
        Path(csv_path).parent.mkdir(parents=True, exist_ok=True)
        with open(csv_path, 'w', newline='', encoding='utf-8') as f:
            w = csv.writer(f, lineterminator='\n')
            w.writerow(['item', 'x_mm', 'y_mm', 'z_mm', 'note'])
            for label, p, note in out:
                w.writerow([label, *(f'{v:.2f}' for v in p), note])
            for label, b in ball.items():
                w.writerow([label, *(f'{v:.2f}' for v in b), f'mat top Z = {mat_mm:g}'])
        emit(f'\nWrote {csv_path}')

    return {
        'fitted_pupils': fitted_pupils,
        'pupil_to_ball_mm': pupil_to_ball_mm,
        'unresolved': unresolved_all,
        'other_parts': other_parts,
    }


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--step', required=True, help='assembly STEP exported from FullStand.SLDASM')
    ap.add_argument('--pcb', default=str(PCB))
    ap.add_argument('--datums', default=str(DATUMS))
    ap.add_argument('--frame-part', default='Base_V2', help='printed part whose origin is the RH origin')
    ap.add_argument('--mat-mm', type=float, default=36.0, help='mat top above the floor the stand stands on')
    ap.add_argument('--sound-mps', type=float, default=343.0, help='speed of sound (343 at 20 C)')
    ap.add_argument('--board-face-mm', type=float, default=1.6, help='component face above the KiCad STEP origin')
    ap.add_argument('--csv', help='write the key positions here')
    a = ap.parse_args()
    try:
        analyze_stand(
            a.step,
            pcb_path=a.pcb,
            datums_path=a.datums,
            frame_part=a.frame_part,
            mat_mm=a.mat_mm,
            sound_mps=a.sound_mps,
            board_face_mm=a.board_face_mm,
            csv_path=a.csv,
        )
    except ValueError as exc:
        sys.exit(str(exc))


if __name__ == '__main__':
    main()
