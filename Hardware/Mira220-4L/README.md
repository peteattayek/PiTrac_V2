<!-- SPDX-License-Identifier: CERN-OHL-S-2.0 -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Mira220-4L Rev E - Raspberry Pi 5 camera

**Four layers, 50 x 50 mm, all 88 parts on top.** Rev E clears the
[Commonlands CLA020-PCG](#cla020-pcg-lens-holder) for flush front mounting
in CAD, with **0.750 mm** minimum nominal clearance to solder lands. It
keeps the circuit, BOM, connectors, mounting holes and optical center of
Rev D and [six-layer Rev C](../Mira220/README.md). All 187 vias are ordinary
through vias, **none in pads**. No small-hole drilling or plated-over fill.

**For quotation, not yet approved for manufacture.** Get written confirmation
of the [0.20 mm sensor lands and WA sensor placement](#before-placing-an-order)
before paying. This prototype has not been fabricated or tested. PiTrac's
existing camera results were obtained with other hardware.

| Purpose | Rev E files |
| --- | --- |
| Open in KiCad 10 | [Project](Mira220-4L.kicad_pro), [schematic](Mira220-4L.kicad_sch), [PCB](Mira220-4L.kicad_pcb), [rules](Mira220-4L.kicad_dru) |
| Quote the PCB | [Gerbers and drills](jlcpcb/production_files/GERBER-Mira220-4L.zip) |
| Quote assembly separately | [BOM](jlcpcb/production_files/BOM-Mira220-4L.csv) and [CPL / pick and place](jlcpcb/production_files/CPL-Mira220-4L.csv) |
| Review | [Assembly, breakout and holder fit (sheet 3), A3](exports/Mira220-4L-assembly.pdf), [schematic, A2](exports/Mira220-4L-schematic.pdf), [top rendering](exports/Mira220-4L-top.png) |

Use the **Rev E ZIP and Rev E CPL together**. Compared with Rev D, 35
capacitors and R13 moved, and five of those capacitors rotated. The BOM is
byte-identical to both earlier revisions. The placement files are not.
Check C18 at **(22.040, 16.370)**, 270 degrees, in the Rev E placement preview.

## JLCPCB quote settings

Start a [new quote](https://cart.jlcpcb.com/quote), not a repeat of a
six-layer order. Check the detected outline and layer count before assembly.

| Option | Select for Rev E |
| --- | --- |
| Delivery format | Single PCB, 50 x 50 mm, 4 layers |
| Material and thickness | FR4 TG135, 1.60 mm nominal |
| Mask / silkscreen / finish | Green / white / **ENIG, 1 microinch** |
| Specify Stackup | **JLC04161H-7628**, 1 oz outer, 0.5 oz inner |
| Min via hole size/diameter | `0.3mm/(0.4/0.45mm)`; actual drill / land 0.30 / 0.45 mm |
| Via Covering | **Plugged** (solder-mask ink), **not** Epoxy Filled & Capped |
| Via Plating Method | **Not Specified** |
| Electrical test / 4-Wire Kelvin Test | Flying Probe Fully Test / No |
| Assembly | **Economic > Top Side**, 2-50 pieces for these options |

If switching from filled vias, reset the plating method: the calculator can
retain paid horizontal plating. Free upgrading from Tented to Plugged is
fine. In the quote tests, selecting `JLC04161H-3313` instead of `7628`
disabled Economic. [Economic PCBA](https://jlcpcb.com/capabilities/pcb-assembly-capabilities)
requires a standard stack and does not list OSP. It lists HASL for some
four-layer builds, but **these sensor lands require ENIG**.

### Cost comparison

Blank-form estimates in USD on 2026-12-21, regular lead time, **per bare
PCB lot**. Rev E retains the quoted four-layer settings. These estimates
are not prices approved against the actual Rev E Gerbers. They
exclude parts, assembly, engineering changes, paid impedance testing,
shipping, taxes and coupons.

| Quantity | Rev C, 6L filled | 4L filled | 4L plugged | Plugged per PCB | Saving vs C per lot |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 5 | $48.90 | $39.09 | **$18.90** | $3.78 | $30.00 |
| 10 | $64.20 | $45.73 | **$25.20** | $2.52 | $39.00 |
| 30 | $61.00 | $74.49 | **$52.60** | $1.75 | $8.40 |

At five the target is $2.00 base plus $16.90 ENIG. Ink plugging avoids
$16.85 for via covering and $3.34 for plating in the four-layer filled
quote. Recheck price breaks: at 30 the six-layer option was cheaper than
four layers with paid filling. **Do not order Rev C with ink plugging**;
it still has vias in component lands.

The [shared parts and feeder breakdown](../Mira220/README.md#parts-and-feeder-costs)
applies unchanged: 13 Basic groups / 71 placements, eight paid Extended
groups / 16 placements and one special-source sensor. No Preferred discount
assumed. At $3 per paid catalog part this is **$24 per order**, excluding S1.
All passives are imperial 0402 (54) or 0603 (23). Recheck stock and fees,
especially U4. If `C2650186` is short, quote `C486059` for the entire U4 line
and confirm the `LM3880MF-1AA/NOPB` timing code. Do not mix timing variants.

## Before placing an order

1. **Resolve the land-size discrepancy.** JLCPCB's
   [rigid PCB capabilities, Traces > BGA](https://jlcpcb.com/capabilities/pcb-capabilities)
   list 0.20 mm with ENIG. Its [four-layer BGA ink-plugging table](https://jlcpcb.com/help/article/bga-design-guidelines---pcb-layout-recommendations-for-bga-packages)
   lists 0.25 mm minimum. Ask engineering to accept the actual 0.20 mm
   land, mask and paste on this process. S1 has 0.50 mm pitch. A 0.20 mm
   land leaves exactly 0.10 mm clearance + 0.10 mm track + 0.10 mm clearance.
   **Do not let CAM enlarge the lands or mask openings.** If declined,
   stop and requote another approved process or redesign the escape.
2. **S1 must be fitted.** Its blank JLCPCB code means source or
   [consign](https://jlcpcb.com/help/article/consignment-part-terms-conditions)
   ams OSRAM `MIRA220-2QM1WA 500U FT SE`, `Q65113A6000`, monochrome,
   AR glass with protective film. Confirm Economic placement and loss
   allowance before purchasing. `C9900072123` is WO, not WA.
3. **Qualify paste, handling and reflow.** A 0.20 mm circular opening gives
   a [stencil area ratio](https://jlcpcb.com/blog/design-guidelines-for-industry-standard-stencils)
   of 0.50 at 100 um or 0.667 at 75 um. Confirm transfer, 1:1 LDI mask
   registration, optical protection, pickup, film removal, X-ray and
   recommended underfill. S1 is MSL 3 (168 h rated floor life), 260 deg C
   package-body maximum, three reflows maximum. Verify actual component
   temperatures and dwell for S1, J1, J2 and X1 on the fixed 255 +/-5 deg C
   Economic line.
4. **Approve the stack and placement preview.** Confirm impedance and
   all 88 top placements against the [drawing](exports/Mira220-4L-assembly.pdf).
   No omitted parts, automatic substitutions or unexplained rotations.
   Requote if a controlled tolerance, special stencil or process is needed.

Suggested order remarks:

```text
Mira220-4L Rev E, 50 x 50 mm, 4L 1.60 mm green ENIG, JLC04161H-7628.
187 plated mechanical THROUGH vias L1-L4, 0.30 mm drill / 0.45 mm land.
Cover both sides and plug all 0.30 mm vias with solder-mask ink.
No via-in-pad, resin fill, copper cap, blind/buried vias or microvias.
Six mounting holes NPTH. Top assembly only; fit all 88 parts including S1 WA.
S1 CSP-87: 0.50 pitch; 0.20 copper, 0.20 mask, 0.20 nominal paste, in mm.
Please confirm 0.20 lands on the 4L plugged process. Keep 1:1 LDI mask.
Confirm 100 ohm differential L1/L2 and L4/L3, stencil, reflow and X-ray.
Keep the lens seat flat and free of raised via plugs, solder and underfill.
HOLD for approval before fabrication, substitutions or CAM changes.
```

## Mechanical and electrical checks

Coordinates are millimetres, component side, lower left origin, +Y up.
J1 faces down and J2 faces up. S1 is at **(25, 26)** with the vacant A1
at lower left, K1 upper left. Two 2.20 mm NPTH lens holes at (15, 26) and
(35, 26) are 20 mm apart. Four 3.20 mm NPTH holes are 4 mm from the two
adjacent edges. Copper-free diameters on all layers are **5 mm at H1/H2
and 7 mm at H3-H6**. The closest fitted lands to H1 and H2 are 3.54 and
3.34 mm from their centers. Other fitted lands clear the maximum sensor
body by at least 1.158 mm.

### CLA020-PCG lens holder

See [sheet 3 of the assembly drawing](exports/Mira220-4L-assembly.pdf).
The supplied Commonlands Rev 1 drawing and STEP show a **solid 1.40 mm
rim** around a 13.20 mm square pocket, 5.50 mm deep. The housing is
16 mm square, 24 mm across the two R2 ears. The 20 mm pilot spacing
matches H1/H2. S1, 20 capacitors and R13 fit inside the pocket; all other
parts sit outside the holder. The holder, screws and lens are **not** in
the PCBA BOM.

The nominal seating face, including both ears, was checked against all
88 body outlines, the plotted masks, 316 paste apertures and front legend.
Rev D had 25 paste apertures under the seat on 21 parts; Rev E has **zero**.

| Lateral clearance to the nominal seat | Minimum | Nearest |
| --- | ---: | --- |
| Nominal part body | 0.840 mm | C11 |
| Oversize body check (0603 at 1.75 x 0.95; 0402 at 1.10 x 0.60 mm) | 0.765 mm | C11 |
| Inside land, mask opening or paste | 0.750 mm | C6, C7, C8, C10, C15, R13 |
| Outside land, mask opening or paste | 0.775 mm | C16 |
| Mounting ear to fitted land | 1.340 mm | C24 |

**Dry-fit unpowered, without the lens.** Do not use a spacer to clear
components. Check the rim and both ears for full contact without rocking.
No front legend or exposed conductors sit under the nominal seat. Covered
tracks can cross it; the nearest plugged via land clears it by only
0.015 mm nominally. Check for raised plugs, solder, residue and underfill.

1. Center the holder on (25, 26) to **+/-0.15 mm per axis** and align its
   sides to the board within **0.5 degree**. Hold it there while fastening.
   The holes alone do not ensure alignment. At a radius of 12 mm, translation
   and rotation together move the seat by at most 0.317 mm. Allow another
   0.10 mm for the plastic edge, 0.05 mm for registration and 0.10 mm combined
   for part displacement or solder beyond the checked outlines. This leaves
   **0.183 mm** lateral reserve. These are assembly limits to verify, not
   guaranteed manufacturing tolerances.
2. Use **M1.6 self-tapping screws** from the rear through the 2.20 mm
   clearance holes into the holder's 1.50 mm pilots. `M2` in the stock
   KiCad footprint name describes the PCB hole, not the screw for this
   plastic. Check engagement, head clearance and board flatness. Never
   force the holder down or load the cover glass.
3. With a measured pocket depth of at least 5.40 mm and installed parts
   no higher than 1.10 mm, the holder roof clears them by at least 4.30 mm.
   S1's maximum package height is 0.7995 mm. **This does not establish lens
   clearance.** Check rear lens protrusion over the full M12 x 0.5 focus
   travel, optical alignment, light seal and image quality on real parts.

The locked `Dwgs.User` outline follows the holder. A separate locked front
rule area blocks pads and footprints over the seat and adds margin while
allowing covered routing. S1 and H1/H2 are locked. Moving C18 back to its
Rev D position in a disposable copy produced keepout errors on the footprint
and both pads. After edits, repeat the fit check as well as DRC.

### Connections and first power

J1 center: (28, 4.025), pin 1 left, 22-pin 0.50 mm bottom contact. J2:
**(25, 47.15)** body center, 180 degrees, pin 1 right. Its KiCad anchor
at (25, 46.70) is not the pickup point. Preserve this correction if
regenerating the CPL. Verify ribbon orientation unpowered; never hot-plug.

**J1 pin 22 is the only supply.** J2 pins 1-4 are switched 1.85 V reference
out, GND, `REQ_EXP` in and `ILLUM_TRIGGER` out. Never backfeed J2 or connect
it directly to the controller's 3.3 V J4. Use one TXS0108E module per camera,
only under the [Phase 7c conditions](../firmware/BENCH_P5_P7_MIC_CAMERA.md#7c--real-cameras-pi-seated).
The [pinouts](../Mira220/README.md#interfaces), [power and timing limits](../Mira220/README.md#power-and-timing)
and [first article checks](../Mira220/README.md#first-article-checks) are
shared with Rev C; use the **Rev E** drawings and placement coordinates.

Start with inspection and X-ray unpowered. Attach probes only unpowered.
Test standalone with J2 open, no Pi or controller, and a current-limited
3.3 V fixture at J1. Confirm at least 350 mA available on VDD25 before
VDD135 starts. Check supply ramps longer than 30 us, VDD25 first (allow
at least 600 us settling), then VDD135, VDD18, stable 38.4 MHz clock and
reset release. Keep the Pi control bus idle through startup. Check reverse
shutdown, discharge, input current, heat and ripple before Pi testing.

## Four-layer routing and validation

| Layer | Copper | Use | Dielectric to next layer |
| --- | ---: | --- | --- |
| L1 / F.Cu | 35 um | All parts, sensor escape, signals and VDD25 | 7628, 0.2104 mm |
| L2 / In1.Cu | 15.2 um | Ground reference for L1 | Core, 1.065 mm |
| L3 / In2.Cu | 15.2 um | Ground reference for L4 | 7628, 0.2104 mm |
| L4 / B.Cu | 35 um | CSI, controls and four supply pours; no parts | - |

Both inner layers are unrouted ground planes. Unlike the suggested
analog/digital split in ams OSRAM DS000642 v9-00, this keeps the high-speed
returns continuous. Verify noise and images on hardware. The [standard
stack](https://jlcpcb.com/impedance) and [impedance calculator](https://jlcpcb.com/pcb-impedance-calculator)
give a nominal 100 ohm differential target with **0.1826 mm width and
0.1501 mm edge gap** on coupled runs. The six CSI legs measure **22.390 mm**
each in planar Gerber copper, with two full-depth transitions each. Short
0.100 mm sensor escapes range from 0.718 to 2.226 mm. Matching does not
guarantee impedance, timing or link performance through the launches.

**DC estimate, not a measurement.** A resistive sheet model of the plotted
fills, tracks, pads and drilled vias used nominal copper at 20 deg C,
assumed 18 um barrel plating and 25 / 15.625 um base meshes. With 350 mA
shared equally across the 18 connected VDD25-family lands, peak supply loss
was about 3.85 mV; sharing the return over 18 functional VSS lands to the
seven grounded J1 contacts gave another 0.92 mV. The separate J1-to-U1
input path dropped about 3.32 mV. With 21/42/6 mA on 13A/D/P the largest
VDD135 drop was about 1.37 mV; 15 mA at X1 alone gave about 0.13 mV on VDD18.
Actual sharing, transients, plating, cable and regulator behavior can differ.
Verify **2.40-2.60 V, 1.25-1.45 V and 1.80-1.90 V at the loads**.

C1-C36 each have a separate ground via, with 0.870-1.254 mm of top trace
from pad center to via center. Inspect the shared internal bias nets for
noise in particular: the longest planar branches to C10 (VDD11D) and C6
(VDDINT_7) are 15.34 and 15.40 mm respectively, each with two transitions.
The sensor's 0.20 mm copper and paste match the supplied reference plots;
the 0.20 mm mask replaces the reference's 0.30 mm openings to protect the
tracks between balls. Five vias occupy the vacant center of the array.

All 23 imperial 0603 capacitors use a [local Samsung CL10 reflow
footprint](MiraCam.pretty/C_0603_1608Metric.kicad_mod), **not the generic
KiCad pattern**. The 0.65 x 0.85 mm lands with a 0.55 mm gap span 1.85 mm
instead of 2.45 mm. This keeps bypass parts close to S1 without putting
solder under the rim. See section 5-4, metric 1608, in the Samsung
[2.2 uF](https://media.digikey.com/pdf/Data%20Sheets/Samsung%20PDFs/CL10A225KO8NNNC_Spec.pdf)
and [4.7 uF](https://media.digikey.com/pdf/Data%20Sheets/Samsung%20PDFs/CL10A475KO8NNNC_Spec.pdf)
specifications. Recheck the pattern and clearances before substituting parts.

### Release checks

- KiCad 10.0.4: zero ERC and DRC violations, zero unconnected items and
  zero schematic parity issues. All 321 distinct pin assignments match
  Revs C and D. All 87 S1 pads and 13 vacancies match DS000642 Table 40.
  All 132 CSI track segments are unchanged from Rev D. Ground
  copper was present at all 168,004 samples along the centerlines and both
  edges of CSI and CLK_IN outside their own transition clearances.
- ZIP: four copper plots, seven fills, 804 track segments, both masks and
  legends, top paste only (316 apertures), outline and two metric drill
  files. All 187 plated centers match copper. Only plated tool `T1C0.300`;
  0.075 mm nominal annulus, 0.280 mm minimum wall spacing, 0.20 mm minimum
  drill-wall clearance to unrelated copper and 0.20 mm minimum mask web.
- Against the [ink-plugging rule](https://jlcpcb.com/help/article/pcb-via-covering),
  all 63,206 via / mask-opening pairs on both sides were checked, including
  same-net pads. Minimum **via copper edge to opening 0.365 mm**, drilled
  edge 0.440 mm. The minimum via land to S1 land gap is 0.3728 mm.
- ZIP SHA-256: `712CE2A96CC0A6F0E379F1F1D34CFCB41D2086171531FEE8401321A89C12D3E7`.
  Replot with the auxiliary origin for artwork, drills and placements.
  Keep the 12 root entries, native `BGAPad,CuDef` metadata, no rear paste,
  and all 87 circular sensor openings. Review all files together after edits.

Use KiCad 10 with its standard libraries. Keep the [local symbols](MiraCam.kicad_sym),
[footprints](MiraCam.pretty/), [models](MiraCam.3dshapes/), [symbol table](sym-lib-table)
and [footprint table](fp-lib-table) together. The vendor reference and
datasheet are not redistributed.

Copyright (C) 2026 PiTrac contributors. [CERN-OHL-S-2.0](../../LICENSES/CERN-OHL-S-2.0.txt).
See the [hardware notice](../../LICENSING.md#hardware--cern-ohl-s-v2) and
[third-party notices](../../THIRD_PARTY_NOTICES.md).
Source location: <https://github.com/peteattayek/PiTrac_V2>
