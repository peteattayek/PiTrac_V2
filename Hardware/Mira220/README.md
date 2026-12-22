<!-- SPDX-License-Identifier: CERN-OHL-S-2.0 -->
<!-- Copyright (C) 2026 PiTrac contributors -->

# Mira220 Rev C - Raspberry Pi 5 camera

**Prototype for quotation, not an approved production build.** This is a new
50 x 50 mm, six-layer board with **all 88 parts on top**. The back carries
routing and a pin legend, not parts or paste. It uses a monochrome 1600 x 1400
global-shutter sensor, two CSI-2 data lanes and a separate 1.8 V trigger port.
The existing PiTrac camera tests used other hardware; this PCB has not been
fabricated or bench-tested.

For the **38 x 38 mm four-layer** layout with no via-in-pad and clearance
for the Commonlands CLA020-PCG, see [Mira220-4L Rev F](../Mira220-4L/README.md).
Its mounting pattern and holder fit do not apply to this 50 mm board. Use
each revision's own Gerbers, CPL and via treatment. Rev C still requires
filled and capped vias.

**Rev C uses the standard 0.30 mm drill option.** All 213 vias have 0.45 mm
lands and pass through all six layers. None are on the sensor balls. This
removes the small-via charges in the [quote comparison](#quoting-at-jlcpcb)
without changing the Rev B circuit, BOM, connectors or optical datum.
**Use the new Gerbers and CPL together:** R13, C31 and C17 moved.

| Purpose | Rev C files |
| --- | --- |
| Edit in KiCad 10 | [Project](Mira220.kicad_pro), [schematic](Mira220.kicad_sch), [PCB](Mira220.kicad_pcb), [design rules](Mira220.kicad_dru) |
| Review | [A2 schematic](exports/Mira220-schematic.pdf), [two-page A3 assembly drawing](exports/Mira220-assembly.pdf), [top rendering](exports/Mira220-top.png) |
| Upload for fabrication | [Gerbers and drills](jlcpcb/production_files/GERBER-Mira220.zip) |
| Upload separately for assembly | [BOM](jlcpcb/production_files/BOM-Mira220.csv) and [CPL / pick and place](jlcpcb/production_files/CPL-Mira220.csv) |

## Parts and feeder costs

**Eight paid catalog feeders instead of sixteen.** The [JLCPCB parts library](https://jlcpcb.com/parts)
snapshot on 2026-12-21 listed all 21 coded lines for Economic PCBA. S1 is
the only unmatched line and **must be fitted**. Counts are distinct part
numbers / placements per board:

| Economic PCBA | Rev A | Rev B and C |
| --- | ---: | ---: |
| Basic | 5 / 43 | 13 / 71 |
| Confirmed Preferred Extended | 0 / 0 | 0 / 0 |
| Other Extended | 16 / 35 | 8 / 16 |
| Special sourcing | 2 / 2 | 1 / 1 |
| Total | 23 / 80 | 22 / 88 |
| Catalog feeder estimate at $3 per distinct paid part | $48/order | $24/order |

The [Economic fee exemption](https://jlcpcb.com/help/article/pcb-assembly-faqs)
applies to Basic and Preferred Extended. No fee waiver is assumed for a
part marked only Extended. The [published price table](https://jlcpcb.com/help/article/pcb-assembly-price)
lists $3.07 per Extended feeder ($24.56 for eight); the comparison uses
$3.00. Recheck classifications and charges at checkout. Any fee for
sourcing or loading S1 is **not** included.

Every capacitor and all but six resistors are Basic. The 16 V 2.2 uF parts
now share [C23630](https://jlcpcb.com/partdetail/C23630) in 0603. C6 and
the 4.7 uF bulk locations share [C19666](https://jlcpcb.com/partdetail/C19666).
These are the eight paid groups; load **one feeder per row**, not per location:

| Fitted locations | JLCPCB code | Manufacturer part |
| --- | --- | --- |
| R13, R20, R21, R23, R25, R26 | [C784579](https://jlcpcb.com/partdetail/C784579) | Yageo RT0402BRD0712KL, 12 kOhm 0.1%, 25 ppm/K |
| U1, U2, U3 | [C2877852](https://jlcpcb.com/partdetail/C2877852) | TI TLV75801PDBVR adjustable 500 mA |
| U4 | [C2650186](https://jlcpcb.com/partdetail/C2650186) | TI LM3880MFE-1AA/NOPB, 10 ms |
| U5, U6 | [C129330](https://jlcpcb.com/partdetail/C129330) | TI TPS3808G18DBVR |
| U7 | [C337496](https://jlcpcb.com/partdetail/C337496) | TI TCA9406DCTR |
| J1 | [C262668](https://jlcpcb.com/partdetail/C262668) | JUSHUO AFC01-S22FCA-00 |
| J2 | [C160404](https://jlcpcb.com/partdetail/C160404) | JST SM04B-SRSS-TB(LF)(SN) |
| X1 | [C2831394](https://jlcpcb.com/partdetail/C2831394) | YXC OT322538.4MJBA4SL |

**U4 stock:** C2650186 showed 24 in stock, 14 available for pre-order.
For a larger batch or shortage, quote **one** replacement for the entire
U4 line: [C486059](https://jlcpcb.com/partdetail/C486059), TI
`LM3880MF-1AA/NOPB` (485 available for pre-order). Same DBV pinout,
sequence 1 and timing AA; the reel quantity differs. Confirm the substitution
and update both the MPN and C-number. Do not use 1AE or 1AF.

Estimated USD **per module**, using each part's tier at fitted quantity
times board count. The last two columns include the $3 per paid MPN
spread over that batch. Savings use unrounded values.

| Boards | A catalog parts | B/C catalog parts | B/C parts + feeders | Reduction vs A incl. feeders |
| ---: | ---: | ---: | ---: | ---: |
| 5 | $9.50 | $4.36 | $9.16 | $9.94 |
| 10 | $8.15 | $3.95 | $6.35 | $6.61 |
| 30, U4 alternate | $7.28 | $4.15 | $4.95 | $3.93 |

This is **not** an assembled-board quote. A uses listed pricing even for
its unavailable U1 and omits its unmatched X1; B and C include X1. All omit
S1. As a scale check, the [WA sensor](https://www.digikey.com/en/products/detail/ams-osram-ag/MIRA220-2QM1WA-500U-FT-SE/21700153)
alone was listed at about $35.06 each at ten by DigiKey, not by JLCPCB.
Allow separately for minimum quantities, attrition, PCB/POFV, setup,
stencil, placement, X-ray, freight and taxes. B and C add 16 solder joints over A
(about $0.03/board at $0.0016/joint). At ten, J1 alone drops from $1.91
to $0.13; U4-U6 together save another $2.59 per board.

## Quoting at JLCPCB

**Start with the Rev C ZIP, not a repeat order of Rev B.** On the
[quote form](https://cart.jlcpcb.com/quote), verify **Single PCB**, 50 x 50 mm,
six-layer FR-4, 1.60 mm, green mask, white legend, 1 oz outer and 0.5 oz
inner copper. Use the following settings:

| Option | Rev C selection |
| --- | --- |
| Material | **FR4 TG135** |
| Surface Finish | **ENIG, 1 microinch** |
| Specify Stackup | Yes, `JLC06161H-3313` |
| Via Covering | **Epoxy Filled & Capped** |
| Min via hole size/diameter | **`0.3mm/(0.4/0.45mm)`** |
| Electrical test | Flying probe, fully test |
| Advanced Options > 4-Wire Kelvin Test | **No** |
| PCB Assembly | **Economic > Top Side**, 2-30 pieces |

**When requoting**, changing just the via option can leave TG155 and
four-wire testing selected. Reset both as above, then wait for the charge
breakdown to refresh. The [drilling table](https://jlcpcb.com/capabilities/pcb-capabilities)
puts 0.30 mm drills on 0.45 mm lands outside the small-via surcharge.
Do not select that option for **Rev B**: its plated drills really are 0.20 mm.

**If Economic is disabled, check Surface Finish first.** The form can
default to OSP. Select ENIG and wait for the price to refresh.
The [Economic options](https://jlcpcb.com/capabilities/pcb-assembly-capabilities)
list only 1.60 mm, green, ENIG, 2-30 pieces for six layers. OSP is not
listed for four-layer Economic either. This is not a missing Gerber layer.
Rev C also needs ENIG for its **0.20 mm BGA lands** under JLCPCB's
[fabrication rules](https://jlcpcb.com/capabilities/pcb-capabilities),
even if assembly changes to Standard. All passives meet the imperial
0402 minimum: 54 x 0402 (1005 metric) and 23 x 0603 (1608 metric).
S1 is exactly at the 0.50 mm BGA pitch limit. Meeting these dimensions
does not guarantee acceptance.

**Send these fabrication notes with the ZIP.** The drill file alone does not
specify via treatment.

```text
Mira220 C, 50 x 50 mm, 6L 1.60 mm green ENIG, top SMT only.
Target JLC06161H-3313. Confirm 100 ohm differential on L1/L2 and L6/L5.
213 plated mechanical THROUGH vias L1-L6, 0.30 mm drill, 0.45 mm lands.
Epoxy fill, planarize and copper cap ALL vias (POFV). No open or tent-only
via-in-pad, blind/buried vias, microvias or HDI. Six mounting holes are NPTH.
S1 CSP-87: 0.50 pitch, 0.20 copper, 0.20 mask, 0.20 nominal paste, in mm.
Keep 1:1 LDI mask; no expansion. No vias on S1 lands. Keep 0.10 mm escapes.
Confirm stencil release, optical handling, underfill, reflow and X-ray.
Fit all 88 parts including S1 WA. Hold for review before substitutions or CAM changes.
```

JLCPCB [advertises POFV on six layers](https://jlcpcb.com/news/free-via-in-pad-6-20-layer-pcbs-pofv).
All via lands meet its [drill + 0.15 mm rule](https://jlcpcb.com/help/article/via-in-pad-pofv-guide).
**Keep POFV:** 138 via centers are still in other fitted components' lands.
Do not substitute tenting or solder-mask plugging. Confirm the actual
process and any parts, fixture or inspection charges.

### Bare-board savings

The initial **Calculated Price** is for the selected PCB quantity, not one
assembled camera. These are **blank-form estimates** in USD (2026-12-21),
not CAM approval or pricing of the uploaded design. Both use ENIG,
the specified stack, regular lead time and no paid impedance test.
Parts, assembly, freight, taxes and coupons are excluded.

| Bare PCBs | Rev B lot | Rev C lot | Rev C per PCB | Lot saving | ENIG included per lot |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 5 | $85.83 | **$48.90** | $9.78 | **$36.93** | $16.90 |
| 10 | $101.66 | **$64.20** | $6.42 | **$37.46** | $17.20 |
| 30 | $100.61 | **$61.00** | $2.03 | **$39.61** | $18.30 |

At five, Rev C was $32.00 plus $16.90 ENIG. Rev B's **minimum via size
($16.85), material upgrade ($3.37) and Kelvin test ($16.71)** disappeared.
Via covering was $0. Recheck the tiers: 30 was cheaper than 10 in this
snapshot. Confirm impedance before manufacture; a paid tolerance/test
can change the price.

**OSP is not a drop-in alternative.** Earlier Rev B comparisons showed
$38.93 for five OSP boards at 50 x 50 mm with a $2 base offer, versus
$69.45 for five at the Standard assembly minimum of 70 x 70 mm. Neither
was a quote for the actual panel or for Rev C's 0.20 mm sensor lands.
At [published rates](https://jlcpcb.com/help/article/pcb-assembly-price),
setup, stencil and the 21 catalog feeders cost $65.90 on Standard versus
$34.27 on Economic (eight paid feeders), a $31.63 difference per batch
before S1 or fixtures.

### Resolve before releasing the order

1. **Match S1 manually.** The blank `JLCPCB Part #` is **not** do-not-fit.
   Require JLCPCB to source or accept and place ams OSRAM
   `MIRA220-2QM1WA 500U FT SE`, `Q65113A6000`, mono CSP with AR glass and
   protective film. The 2000-unit reel code is `Q65114A0087`.
   [C9900072123](https://jlcpcb.com/partdetail/20535571-Mira220_2QM1WO_FTSE/C9900072123)
   is **WO**, plain glass without film, not the selected WA. Confirm stock,
   Economic eligibility, lead time and spare quantities for placement losses
   before buying or [consigning parts](https://jlcpcb.com/help/article/consignment-part-terms-conditions).
2. **Approve the actual reflow profile.** Economic lists a non-adjustable
   255 +/-5 deg C. The [AFC01 specification](https://atta.szlcsc.com/upload/public/pdf/source/20250819/F4C661A47AD5F53CB90EA594CEC7366F.pdf)
   includes a measured reflow example near 260 deg C on p. 8, not approval
   for every profile. Confirm time and peak at J1, J2, X1 and S1. S1's
   **package-body** limit is 260 deg C, three reflows maximum.
3. **Qualify the CSP process.** Require approval of the 0.20 mm copper lands,
   1:1 LDI mask registration, flat caps and paste transfer. The
   [stencil area ratio](https://jlcpcb.com/blog/design-guidelines-for-industry-standard-stencils)
   for a circular opening is diameter / (4 x thickness). At 0.20 mm diameter
   it is only 0.50 for a 100 um stencil; 75 um would give 0.667. Ask for a
   qualified stencil/paste process, not a blind increase in aperture size.
   S1 is MSL 3 (168 h rated floor life). Agree on dry handling, pickup, film
   removal, clean glass, X-ray inspection and the maker's recommended underfill.
4. **Check the [stack](#stack-and-routing) and placement preview.** Approve
   the stack and impedance before fabrication. Verify **88 top placements**
   against both pages of the drawing, especially S1, J1, J2, X1 and U7.
   Do not accept an automatic substitution, skipped part or unexplained rotation.

If the process or parts cannot be approved on Economic, request a Standard
quote with a compatible profile and supplier panelization/rails. The published
Standard minimum is 70 x 70 mm; do not enlarge the finished board.

## Mechanical datum and orientation

All coordinates below and in the [CPL](jlcpcb/production_files/CPL-Mira220.csv)
are **mm, component side, lower-left origin, +X right, +Y up**. J2 is at the
top and J1 at the bottom. Angles are counterclockwise.

| Feature | X, Y | Check |
| --- | --- | --- |
| S1, 0 deg | 25.00, 26.00 | Optical center 24.00 below top edge. K1 upper left; **A1 absent at lower left** (22.75, 23.75). A2 is to its right. |
| H1, H2 | 15, 26 and 35, 26 | 2.20 mm non-plated holes for M2, 20.00 mm apart |
| H3-H6 | X = 4 or 46, Y = 4 or 46 | 3.20 mm non-plated holes for M3, 42 mm square |
| J1, 0 deg | 28.00, 4.025 | Pin 1 left; ribbon exits down |
| J2, 180 deg | 25.00, 47.15 | Pin 1 right; wires exit up |
| X1, 180 deg | 33.10, 39.40 | Pin 1 upper right |
| U7, 180 deg | 42.90, 17.00 | Pin 1 lower right; U1-U6 are 0 deg, pin 1 upper left |

J1 uses the nominal housing center as its footprint origin. Its first and
last signal pads are at (22.75, 7.05) and (33.25, 7.05). The 2.00 x 1.60 mm
tab centers are (21.05, 4.37) and (34.95, 4.37). J2 uses its **body center**
in the CPL rather than the native (25.00, 46.70) anchor. Check the assembler's
library orientation and pickup points against the numbered pads.

S1's maximum body is 5.4726 x 5.4698 mm, maximum package height 0.7995 mm.
The closest passive land starts 3.875 mm from the optical center. All
other fitted lands clear the maximum S1 body by at least 1.055 mm.
The nearest fitted land is
2.84 mm from each M2 hole center. These are **not** guaranteed screw-head or
lens-holder clearances. Provide relief for 0402 and 0603 parts around S1.
Check the actual holder, spacers, lens and focus without loading the glass.
No holder, lens, fasteners, cable or external translator is in the assembly BOM.

## Interfaces

### J1 - Raspberry Pi 5 CAM/DISP

JUSHUO `AFC01-S22FCA-00`, horizontal bottom contact. Use a **22-to-22,
0.50 mm pitch** FFC with a compatible 0.30 mm end stiffener. Exposed contacts
face the camera PCB at J1. Check the [Pi pinout](https://github.com/raspberrypi/documentation/blob/master/documentation/asciidoc/accessories/camera/pinouts.adoc)
at the other end. Cable handedness is untested: verify pin-to-pin continuity
**unpowered**, especially 1 to 1 (GND) and 22 to 22 (3.3 V). Never hot-plug.

| J1 pin(s) | Connection |
| --- | --- |
| 1, 4, 7, 10, 13, 16, 19 and tabs | GND |
| 2, 3 | D0 negative, positive |
| 5, 6 | D1 negative, positive |
| 8, 9 | Clock negative, positive |
| 11, 12, 14, 15 | Unused data lanes 2 and 3, open |
| 17 | CAM_IO0 / CAM_EN, active high, 1.5 kOhm pull-down |
| 18 | CAM_IO1, open; clock generated locally |
| 20, 21 | Pi SCL, SDA at 3.3 V |
| 22 | PI_3V3 input, sole board supply |

U7 translates **only** the Pi control bus to VDD18. It has internal 10 kOhm
pull-ups. OE connects directly to switched VCCA as in
[TI TCA9406 Figure 11](https://www.ti.com/lit/ds/symlink/tca9406.pdf), not
to the slow, open-drain reset. **Keep the camera bus idle during supply
ramps and until reset releases.** Do not rely on isolation during ramps.
Both address straps low give **7-bit 0x54**. CCI supports 100 or 400 kbit/s.

### J2 - trigger and illumination timing

JST SH `SM04B-SRSS-TB(LF)(SN)`, 1.00 mm pitch. **1.8 V logic only. Do not connect
directly to the controller's 3.3 V J4.** Pin order left to right on top is
4, 3, 2, 1; the underside legend reads from the opposite side.

| J2 pin | Direction at camera | Signal |
| --- | --- | --- |
| 1 | Out | Switched VDD18 translator reference, **1.85 V nominal**; do not backfeed |
| 2 | - | GND |
| 3 | In | `REQ_EXP`, active high, at least 10 us; R12 = 100 kOhm to ground |
| 4 | Out | `ILLUM_TRIGGER`, 1.8 V timing signal, not a load driver |

Use **one external TXS0108E per camera**, short wires, VA from that camera's
J2.1, VB from controller J5.2 and common ground. Follow the
[wiring sheet](../firmware/BRINGUP_NEW_BOARD.md#step-134--the-sheet-that-goes-with-the-board)
including its parallel trigger channels. Do not share 1.8 V rails. `REQ_FRAME`,
test modes and NC-VSS balls E3/F3 are grounded. `READ_TRIGGER` is unused;
D3 uses its internal pull-up. C10, E7, F7 and G7 on S1 are unconnected.

## Power and timing

This design follows the supplied **ams OSRAM DS000642 v9-00 (2025-09-26)**,
especially sections 4, 7 and 10, rather than copying the older double-sided
reference. All three [TLV75801P](https://www.ti.com/lit/ds/symlink/tlv758p.pdf)
LDOs are rated for 500 mA and have active discharge.

| Rail | Nominal | Required at loads | Calculated DC corners | Sensor peak excluding startup |
| --- | ---: | --- | --- | --- |
| U1 VDD25 | 2.504 V | 2.40-2.60 V | 2.429-2.582 V | 168 mA |
| U2 VDD135 | 1.357 V | 1.25-1.45 V | 1.300-1.415 V | 21 / 42 / 6 mA for 13A / 13D / 13P |
| U3 VDD18 | 1.850 V | **1.80-1.90 V** | 1.812-1.888 V | 0.6 mA excluding clock and interface |

The 1V8 label denotes the logic family. S1 allows 1.70-1.90 V, but the
[YSO110TR](https://www.yxcxtal.com/product/yso110tr.html) oscillator starts
its specified range at 1.80 V. The shared rail, including J2 pin 1, is set
near the middle of the overlap. Do not substitute a nominal 1.8 V LDO.

`Vout = 0.55 x (1 + Rtop/Rbottom)`. Parallel branches below use `||`.

- U1: R20 / (R21 || R22) = 12k / (12k || 4.7k).
- U2: R8 / R9 = 22k / 15k.
- U3: (R23 + R24) / (R25 || (R26 + R27)) = (12k + 2.2k) / (12k || (12k + 33 ohms)).

Corners round outward. They include 0.1% / 25 ppm/K for the 12k parts,
1% / 100 ppm/K for the other divider resistors, 65 K deviation from 25 deg C,
0.1 uA FB current and 7.5 mV line regulation. U1/U2 use 1.5% regulator
accuracy; U3 uses 1% and **requires junction temperature at or below 85 deg C**
for that budget. These are calculations, not a temperature rating. TI lists
only *typical* load regulation (30 mV/A). Measure load steps, wiring drops,
noise, X1 supply and heating; the DC budget does not guarantee these margins.

**VDD25 needs at least 350 mA available between its ramp and the 1.35 V ramp.**
Check the Pi port, cable, 3.3 V supply, inrush and J1's 0.5 A/contact
rating before using two cameras. Do not infer input capacity from the LDO
rating. With a 10k flag pull-up, 10k series resistor and 15k pull-down on
each EN, a 0.4 V flag low gives less than 0.245 V at EN. A released flag
gives over 1.31 V at a 3.135 V input (EN thresholds 0.3 / 1.0 V).

| Nominal time after CAM_EN high | Action |
| --- | --- |
| 10.4 ms | U4 FLAG1 enables VDD25 |
| 20.4 ms | U4 FLAG2 enables VDD135 |
| 30.4 ms | U4 FLAG3 enables VDD18 |
| ~50.9 ms | U5 senses VDD18, then releases `XO_EN` to enable X1 |
| ~70.9 ms | U6 senses **`XO_EN`**, then releases `ARST_N` |

These are estimates, not measured crossings. The [LM3880-1AA](https://www.ti.com/lit/ds/symlink/lm3880.pdf)
has 10 ms steps (+/-15%) and the LDO startup is typically 0.5 ms.
Both [TPS3808G18](https://www.ti.com/lit/ds/symlink/tps3808.pdf) supervisors
have CT open (12-28 ms each). Even the shortest U6 delay exceeds X1's
3 ms specified startup. U6 senses the enable level, **not actual clock edges**.
Verify `XO_EN` at R6 rises above 1.74 V with X1 fitted. At 1.80 V the
15k pull-up leaves about 2 uA of extra sink-current margin after U5/U6
leakage and sense current; confirm X1's OE loading. Check the clock is
stable before reset releases. R7 pulls TP5 up to VDD18; require at least
0.7 x VDD18 high and at most 0.3 x VDD18 low.

Stop capture before driving CAM_EN low. U6 manual reset acts directly;
R5/C50 delay U5 manual reset so the clock stops next, before U4 turns off
VDD18, VDD135 and VDD25. Keep PI_3V3 on until all rails discharge.

- Check pin 17 high at least 0.8 x PI_3V3 and low at most 0.4 V. Budget
  about 2.7 mA on the rising edge (2.2 mA steady at 3.3 V). R1 defaults off.
- With 3.3 V +/-5%, 50-130 nF effective C50, 2% resistor allowances, 70k
  minimum MR pull-ups and U4's typical 7 uA bias, the RC model takes
  at least 65 us to leave guaranteed high from a valid high, and reaches
  guaranteed low within 3 ms driven low or 4.2 ms with pin 17 floating
  or pulled up through 10k or more. The first U4 step is at least 8.5 ms.
  U6's MR propagation is 150 ns *typical*, not a maximum. Scope the order.
- Require all supply ramps longer than 30 us in both directions. Allow at
  least 600 us **after** VDD25 settles; finish each subsequent ramp before
  the next step. Check the normal shutdown flags finish by about 35 ms,
  and verify discharge and restart with the host's 40 ms off-on interval.

**Interrupted cycles are different:** U4 may complete the current
sequence and wait about 120 ms before reversing. After an interruption hold
CAM_EN low for at least 250 ms and check all rails are discharged before retrying.
Do not rely on the normal 40 ms off-on delay in that case.

**Bias and bypass:** VDD25 also feeds VDD25A, VDD25R and VDDINT_1. C1-C5,
C7-C11 are individual 2.2 uF / 16 V capacitors for VDDINT_2 through _6,
VDDNEG_1/2 and VDD11A/D/P. C6 is 4.7 uF / 16 V on VDDINT_7, C12 is 1 uF /
25 V on C_EXT. R13 is 12 kOhm, 0.1%, 25 ppm/K. C13-C30 provide 18 local 2.5 V
bypasses, C31-C33 three on 1.8 V and C34-C36 three on 1.35 V. C37-C42
serve the LDOs, C43-C48 the logic and clock, C49 the cable entry and C50
the clock shutdown delay. Check effective ceramic capacitance under bias;
each LDO needs at least 0.47 uF effective output capacitance for stability.

## Stack and routing

The [JLC06161H-3313 stack](https://jlcpcb.com/impedance) is the design target.
Confirm availability as a standard build. Do not accept a different outer
dielectric without checking the 100 ohm differential geometry.

| Layer | Copper, mm | Function | Dielectric to next layer, mm |
| --- | ---: | --- | --- |
| L1 / F.Cu | 0.0350 | Components and signals | 3313, 0.0994 |
| L2 / In1.Cu | 0.0152 | GND | Core, 0.5500 |
| L3 / In2.Cu | 0.0152 | VDD25, PI_3V3 and escapes | 2116, 0.1088 |
| L4 / In3.Cu | 0.0152 | VDD18, VDD135 and escapes | Core, 0.5500 |
| L5 / In4.Cu | 0.0152 | GND | 3313, 0.0994 |
| L6 / B.Cu | 0.0350 | Signals, no assembly | - |

The modeled materials including mask total 1.5584 mm; order **1.60 mm
nominal**. Rev C uses common, continuous reference planes rather than the
datasheet's suggested analog/digital ground split to avoid interrupting the
CSI-2 returns. Check noise and image quality on hardware.

**Sensor escape:** Rev B put 44 vias directly on S1 balls. Rev C routes
between the balls to the central vacancies and the perimeter instead.
The 0.20 mm copper and paste diameters match the supplied reference plots.
At 0.50 mm pitch this leaves a 0.30 mm channel: a 0.10 mm track plus
0.10 mm on each side. Rev C uses **0.20 mm 1:1 LDI mask openings**, not
the reference's 0.30 mm openings, to keep clearance to the adjacent
tracks. See the [top copper detail on page 2](exports/Mira220-assembly.pdf).

All six CSI-2 conductors measure **21.9206 mm planar length** each in the
Gerbers, with two L1-L6 transitions per conductor. Coupled runs use
0.125 mm width and 0.220 mm nominal edge gap. D0+/-, D1- and CLK- use
short 0.100 mm sections on L1 at S1 (longest 1.865 mm or less).
L2 and L5 are the adjacent ground references. The estimated 97-103 ohms
is for the nominal coupled geometry, not the launches, bends or vias.
Neither planar matching nor that estimate is a signal-integrity test.

## First article checks

1. **No Pi, controller or power connected.** Inspect orientation, X-ray S1,
   check for shorts and verify connector continuity. Attach probes only while
   unpowered. Leave J2 open for the first tests.
2. **Standalone current-limited 3.3 V fixture on J1 only**, with adequate
   startup capacity. Hold pin 17 low, then drive it high at 3.3 V. Reference
   all measurements to TP6. Check TP1 (3.3 V input), TP7 (enable), TP2
   (2.5 V), TP3 (1.35 V), TP4 (1.85 V) and TP5 (reset low, then ~1.85 V)
   against the [power and timing limits](#power-and-timing). Check CLK_IN
   at R10/R11: 38.4 MHz +/-50 ppm, 45-55% duty, at most 200 ps cycle-to-cycle
   jitter. X1's integrated phase jitter is **not** a cycle-to-cycle guarantee.
   Confirm enable/disable, shutdown and restart. Check SDA/SCL for glitches
   or backfeed while cycling the supplies. Stop on a short, droop,
   out-of-order event or heating.
3. **One standalone Pi 5 camera, fixture removed, J2 open.** Power off before
   fitting the verified ribbon. Follow the [installer and reboot checks](../../Software/camera-comparison/README.md#install-mira220-and-edit-boot-configuration-manually).
   The [pinned overlay](https://github.com/ams-OSRAM/mira220_v4l2_driver/blob/aeedd655d12f6698000416aa6fd94b6f4dfa7b16/dts/rpi/mira220-overlay.dts)
   uses 120 ms startup and 40 ms off-on delays; the [endpoint](https://github.com/ams-OSRAM/mira220_v4l2_driver/blob/aeedd655d12f6698000416aa6fd94b6f4dfa7b16/dts/rpi/mira220.dtsi)
   uses lanes 1, 2 at 750 MHz link frequency. Use `dtoverlay=mira220-nir`
   (add `,cam0` for CAM/DISP0). Check that initialization polls PLL lock
   (`0x50DC` bit 0), writes `0x02` to `0x401E` and `0x3B` to `0x4038`, then
   restores OTP calibration. Do not race the driver with manual register writes.
4. Run [Prove Mira220 alone](../../Software/camera-comparison/README.md#2-prove-mira220-alone)
   for 10 s. Expect `VERIFIED_SINK_ONLY`; also check actual images, noise
   and focus. A successful sink test does not validate triggering.
5. **Only for controller integration**, first meet the [Pi seating gate](../firmware/BENCH_P8_PI.md#80--the-gate-do-not-seat-a-pi-until-every-line-is-ticked).
   Follow [Phase 7c](../firmware/BENCH_P5_P7_MIC_CAMERA.md#7c--real-cameras-pi-seated)
   with SW2 taped over, the seated Pi's USB-C unplugged and the external level
   shifter per camera. The driver starts free-running; use the
   [slave-mode procedure](../../Software/camera-comparison/TRIGGER.md) **after every stream start**.

## What was checked and what to preserve

- KiCad 10.0.4 reported zero ERC and DRC violations, unconnected items and
  schematic parity issues. All 87 ball positions and 13 vacancies were
  compared to DS000642 Table 40, and 321 distinct schematic pin connections
  to the PCB. All 321 pin assignments match Rev B. The sampled centerlines
  and both edges of the CSI-2 and CLK_IN traces had ground copper outside
  their own via clearances. The [custom rules](Mira220.kicad_dru) prohibit
  blind, buried and microvias and limit intra-pair skew to 0.10 mm.
  The project minimum via drill and land are now 0.30 and 0.45 mm.
- The ZIP was checked against the saved board: six copper layers, six fills,
  547 track segments, both masks and legends, top paste only (316 apertures),
  outline and two metric drill files. The sole plated tool is `T1C0.300`;
  all 213 centers match the copper exactly. Nominal annulus is 0.075 mm,
  minimum wall spacing 0.2515 mm, drill wall to unrelated copper at least
  0.20 mm and minimum mask web 0.20 mm. S1 openings clear unrelated
  tracks by at least 0.10 mm.
  The minimum plotted legend stroke is 0.15 mm; text height is at least 1 mm.
  The smallest inter-component passive land gap is 0.36 mm; see the
  [SMT spacing table](https://jlcpcb.com/help/article/minimum-spacing-for-smd-components).
- When replotting, use the auxiliary origin for plots, drills and placement.
  Preserve all **87 circular 0.200 mm S1 lands, mask and paste openings**.
  Automatic mask-web merging is off. The ZIP contains the 14 unmodified
  KiCad plots and drills; keep the native `BGAPad,CuDef` X2 attribute.
- For [JLCPCB assembly exports](https://jlcpcb.com/help/article/how-to-generate-the-bom-and-centroid-file-from-kicad),
  expand BOM ranges, preserve S1, apply the J1/J2 body centers above,
  and check that BOM and CPL list the same 88 parts. Do not populate H1-H6,
  FID1-FID3 or TP1-TP7. Recheck [fabrication limits](https://jlcpcb.com/capabilities/pcb-capabilities)
  and the actual quote for every revision.

Open the project with KiCad 10's standard footprint and 3D libraries installed.
Keep the [local symbols](MiraCam.kicad_sym), [footprints](MiraCam.pretty/),
[models](MiraCam.3dshapes/), [symbol table](sym-lib-table) and
[footprint table](fp-lib-table) together. The local 0402 footprints omit tiny
silk ticks between pads. Local 3D bodies are nominal visual envelopes, not
certified mechanical models. The supplied datasheet and Altium reference are
not redistributed.

Copyright (C) 2026 PiTrac contributors. [CERN-OHL-S-2.0](../../LICENSES/CERN-OHL-S-2.0.txt).
See the [hardware notice](../../LICENSING.md#hardware--cern-ohl-s-v2) and
[third-party notices](../../THIRD_PARTY_NOTICES.md).
Source location: <https://github.com/peteattayek/PiTrac_V2>
