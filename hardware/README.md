# CareConnect hardware, PCB Rev 0.1 (DRAFT)

**Status: draft layout. Do not order production boards yet.** Before you order:

1. Open each `.kicad_pcb` in KiCad 7 or newer.
2. Press **B** to refill the zones, then run DRC.
3. Have the design house review the layout. Order **5 prototype boards** of each design first.

There are two boards. Both use the same processor and radio. Their pin map matches the Heltec WiFi LoRa 32 V3, so the CareConnect firmware runs on them with only small configuration changes.

| Board | Use | Size | Parts (fitted / not fitted) | Nets | Routing |
|---|---|---|---|---|---|
| **CC-PB-01** | Patient call button. Runs on 3×AA cells. Has 4 membrane keys, 2 LEDs and an optional buzzer. | 64 × 42 mm, 4 layers | 43 / 5 | 43 | 100 % routed, 83 vias |
| **CC-RL-01** | Floor relay and Pi hub radio. Powered from USB‑C, with a backup Li‑ion cell and charger. Has a buzzer and BOOT/RESET buttons. | 80 × 55 mm, 4 layers | 67 / 2 | 56 | 100 % routed, 113 vias |

## What is in each board folder

| Folder / file | For whom | Contents |
|---|---|---|
| `<board>_Rev0.1_gerbers.zip` | PCB fabricator | All Gerber and drill files in one zip. Upload this file as it is. |
| `gerbers/` | PCB fabricator | Gerber X2 files: F/In1/In2/B copper, both masks, top paste, both silkscreens, Edge.Cuts. Excellon drill files: PTH and NPTH. |
| `assembly/*_BOM.csv` | Assembler / buyer | Bill of materials grouped by part. Columns: designators, value, manufacturer, MPN, footprint, fit/DNP and notes. |
| `assembly/*_pick_and_place.csv` | Assembler | Part centres in mm. Origin is the bottom‑left corner of the board, Y up. All parts are on the top side. |
| `assembly/*_assembly_top.pdf` | Assembler | Assembly drawing with pin‑1 / cathode dots and DNP parts marked. |
| `assembly/*_netlist.csv` | Design house | Every net and the pins on it. This is the schematic connection list. |
| `kicad/` | Design house | `.kicad_pcb` (KiCad 7 format) with all footprints, tracks, vias, plane zones and keep‑outs. `.kicad_pro` holds the design rules. Also included: the Specctra `.dsn`/`.ses` files from the autorouter. |
| `reports/` | Everyone | DRC report, a copper review image, and top and bottom renders made from the Gerbers. |

## Common design rules (both boards)

- **Stackup:** 4 layers, 1.6 mm FR‑4, Tg ≥ 150.
  - L1 F.Cu: signals and parts
  - L2 In1.Cu: solid GND plane
  - L3 In2.Cu: solid 3V3 plane
  - L4 B.Cu: signals
  - Outer copper 1 oz, inner copper 0.5 oz or 1 oz. No impedance control is needed, because the RF path stays inside the radio module.
- **Rules:** track 0.20 mm, clearance 0.20 mm, power tracks 0.40 mm.
  - Via 0.6 mm pad with 0.3 mm drill, tented on both sides.
  - Copper stays at least 0.4 mm from the board edge.
  - Planes are pulled back 0.5 mm from the edge.
- **Finish:** ENIG, green solder mask on both sides, white silkscreen, board corner radius 1 mm.
- **Antenna keep‑out:** the ESP32‑S3 PCB antenna sits at the right‑hand board edge. No copper on any layer is allowed in the hatched area.
  - The module is placed so its antenna end reaches 0.3 mm past the board edge. This is intended (Espressif placement option).
- **No top‑layer tracks under the module bodies.** Each module ground pad has its own via to the GND plane.
- **Radio:** Seeed Wio‑SX1262 with the IPEX (u.FL) connector. There is no RF trace on our PCB.
  - The relay uses an IPEX‑to‑SMA bulkhead pigtail and an 868 MHz 2 dBi antenna on the enclosure.
  - The patient button uses a small IPEX 868 MHz antenna inside the enclosure.

## Checks already done

- The placement check found no overlapping courtyards.
- The ccpcb checker ran independently of the autorouter. It checked clearance, track width, via ring, drill spacing, edge and NPTH clearance, keep‑outs, and connectivity of every net including the planes.
  - Result: **0 errors and 0 warnings on both boards.** Details are in `reports/*_DRC.txt`.
- Gerbers and drills were re‑read with an independent parser (gerbonara). The renders in `reports/` come from those files.
- The `.kicad_pcb` files were parsed with kiutils. KiCad itself was **not** available in the build environment. That is why the KiCad DRC step above is required.

## Must be checked by the design house before fabrication

1. **Draw a full schematic** from `assembly/*_netlist.csv` and this README, then run KiCad *Update PCB from Schematic*. The netlist is the source of truth. Only the PCB file exists today.
2. **Wio‑SX1262 pinout and footprint.** Use the Seeed OPL footprint `MODULE12P-1.27-11X11.6MM`. Confirm the pins against Seeed's current datasheet:
   - 1 RF_SW, 2 MISO, 3 MOSI, 4 SCK, 5 RESET, 6 NSS
   - 7 GND, 8 3V3, 9 ANT (not used on the IPEX version), 10 GND
   - 11 BUSY, 12 DIO1
3. **TP4056 package** (relay board). The footprint is ESOP‑8 with a 2.29 × 3.0 mm exposed pad and 6 open 0.3 mm vias in that pad. Plugged vias are optional.
4. **USB‑C receptacle:** HRO TYPE‑C‑31‑M‑12. The shell slots are in the PTH drill file as routed slots (G85).
5. **Patient keypad connector J2:** a 2.54 mm 1×6 header is used as a placeholder. Change it to the connector the membrane‑keypad supplier specifies.
6. **Enclosure fit:** check the mounting holes (M2.5 on CC‑PB‑01, M3 on CC‑RL‑01), the LED light‑pipe positions, the button and USB‑C openings, and the antenna/SMA location against the enclosure drawing.

## Firmware changes these boards need (CareConnect repo)

- Set `RF_SW` on GPIO38 with RadioLib `setRfSwitchPins` (high = receive).
- On the patient button, set the low‑battery threshold for 3×AA. The battery divider reads ×4.9 on GPIO1, enabled by GPIO37 (same as the Heltec V3).
- On the relay board:
  - VBUS sense on GPIO15 (×2 divider)
  - Charge status on GPIO16 (active low, enable the internal pull‑up)
  - Buzzer on GPIO47
- The relay USB‑UART chip is a CH340C (USB ID 1a86:7523). Add `*1a86*` to the Pi's `find_port` pattern list.

## Rebuilding

`tools/` contains the generator scripts: footprints, netlist and placement are in `pb01.py` and `rl01.py`. Run `python3 build_board.py pb01 <out>`.

Requirements:
- the KiCad footprint libraries
- the Espressif KiCad library
- the Seeed OPL library
- Freerouting 2.0.1 (Java 21)

Security: these files contain no firmware, network key or password. Keep it that way when sending them to vendors.
