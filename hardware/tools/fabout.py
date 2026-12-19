"""Assembly outputs: BOM, pick-and-place, netlist, assembly drawing, DRC report, renders."""
import csv
import os

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle, Circle

MFR = [("CL", "Samsung Electro-Mechanics"), ("RC", "Yageo"), ("TPS", "Texas Instruments"), ("DMG", "Diodes Inc."),
       ("2N7002", "Diodes Inc."), ("BAT54", "Diodes Inc."), ("PESD", "Nexperia"), ("LTST", "Lite-On"),
       ("ESP32", "Espressif Systems"), ("Seeed", "Seeed Studio"), ("JST", "JST"), ("Tag-Connect", "Tag-Connect"),
       ("TP4056", "NanJing Top Power"), ("AP2112", "Diodes Inc."), ("CH340", "WCH (Jiangsu Qinheng)"),
       ("USBLC6", "STMicroelectronics"), ("HRO", "Korean Hroparts (HRO)"), ("B5819", "Diodes / MDD"),
       ("AO3401", "Alpha & Omega"), ("MMBT3904", "onsemi / Nexperia"), ("Magnetic", "any"), ("SMA", "any"),
       ("Membrane", "custom"), ("MLT", "TDK"), ("BS-", "any"), ("KH-", "Kinghelm"), ("PTS", "C&K"), ("Bourns", "Bourns"), ("Omron", "Omron"), ("2.54", "any")]


def mfr(mpn):
    for k, v in MFR:
        if mpn.startswith(k):
            return v
    return ""


def centre(c):
    pads = c.abs_pads()
    if c.ref.startswith("U") or not pads:
        x1, y1, x2, y2 = c.courtyard()
    else:
        x1 = min(p["x"] - p["w"] / 2 for p in pads)
        x2 = max(p["x"] + p["w"] / 2 for p in pads)
        y1 = min(p["y"] - p["h"] / 2 for p in pads)
        y2 = max(p["y"] + p["h"] / 2 for p in pads)
    return (x1 + x2) / 2, (y1 + y2) / 2


def is_part(c):
    return bool(c.mpn) and not c.ref.startswith(("H", "TP"))


def bom(b, path):
    groups = {}
    for c in b.comps:
        if not is_part(c):
            continue
        key = (c.value, c.mpn, c.fpname.split(":")[1], c.dnp)
        groups.setdefault(key, []).append(c)
    rows = []
    def refkey(r):
        import re
        m = re.match(r"([A-Z]+)(\d+)", r)
        return (m.group(1), int(m.group(2))) if m else (r, 0)
    for (val, mpn, fpn, dnp), cs in sorted(groups.items(), key=lambda kv: (kv[0][3], refkey(kv[1][0].ref))):
        refs = sorted((c.ref for c in cs), key=refkey)
        notes = "; ".join(f"{c.ref}: {c.note}" for c in sorted(cs, key=lambda c: refkey(c.ref)) if c.note)
        rows.append([len(cs), " ".join(refs), val, mfr(mpn), mpn, fpn, "NO (DNP)" if dnp else "YES", notes])
    with open(path, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["Item", "Qty per board", "Designators", "Value", "Manufacturer", "MPN", "Footprint", "Fit", "Notes"])
        for i, r in enumerate(rows, 1):
            w.writerow([i] + r)
    return rows


def cpl(b, path):
    with open(path, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["Designator", "Value", "Footprint", "Mid X (mm)", "Mid Y (mm)", "Rotation (deg)", "Layer", "Fit"])
        for c in b.comps:
            if not is_part(c):
                continue
            x, y = centre(c)
            w.writerow([c.ref, c.value, c.fpname.split(":")[1], f"{x:.3f}", f"{b.h - y:.3f}", f"{c.rot % 360:.1f}",
                        "Top", "DNP" if c.dnp else "Yes"])


def netlist(b, path):
    with open(path, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["Net", "Pins"])
        for net, pads in sorted(b.nets().items()):
            pins = sorted({f'{p["ref"]}.{p["name"]}' for p in pads})
            w.writerow([net, " ".join(pins)])


def assembly_pdf(b, path, title):
    s = 0.25
    fig, ax = plt.subplots(figsize=(11.69, 8.27))
    ax.add_patch(Rectangle((0, 0), b.w, b.h, fill=False, ec="black", lw=1.0))
    for c in b.comps:
        x1, y1, x2, y2 = c.courtyard()
        ax.add_patch(Rectangle((x1, y1), x2 - x1, y2 - y1, fill=True, fc="#f4f6f7" if not c.dnp else "#ffffff",
                               ec="#2c3e50" if not c.dnp else "#aab7b8", lw=0.5, ls="-" if not c.dnp else "--"))
        for p in c.abs_pads():
            fc = "#c0392b" if p["kind"] == "smd" else "#d4ac0d"
            if p["shape"] == "circle":
                ax.add_patch(Circle((p["x"], p["y"]), p["w"] / 2, fc=fc, ec="none", alpha=0.55))
            else:
                ax.add_patch(Rectangle((p["x"] - p["w"] / 2, p["y"] - p["h"] / 2), p["w"], p["h"], fc=fc, ec="none", alpha=0.55))
        for pts, wd, filled in c.graphics(".Fab"):
            xs, ys = [p[0] for p in pts], [p[1] for p in pts]
            ax.plot(xs, ys, color="#7f8c8d", lw=0.3)
        for (hx, hy, d) in c.holes():
            ax.add_patch(Circle((hx, hy), d / 2, fc="white", ec="black", lw=0.4))
        cx, cy = (x1 + x2) / 2, (y1 + y2) / 2
        big = (x2 - x1) > 5
        fs = 6 if big else 3.6
        rot = 90 if (y2 - y1) > (x2 - x1) * 1.4 and not big else 0
        ax.text(cx, cy, c.ref + ("\n(DNP)" if c.dnp else ""), ha="center", va="center", fontsize=fs, rotation=rot,
                color="#1b2631" if not c.dnp else "#7f8c8d", fontweight="bold")
        # pin-1 marker
        p1 = [p for p in c.abs_pads() if p["name"] == "1"]
        if p1 and (len(c.abs_pads()) > 2 or c.ref.startswith("D")):
            ax.add_patch(Circle((p1[0]["x"], p1[0]["y"]), 0.25, fc="#1f618d", ec="none"))
    for k in b.all_keepouts(full_only=True):
        ax.add_patch(Rectangle((k[0], k[1]), k[2] - k[0], k[3] - k[1], fill=False, hatch="///", ec="#e67e22", lw=0.4))
        ax.text((k[0] + k[2]) / 2, (k[1] + k[3]) / 2, "ANTENNA\nKEEP-OUT\nall layers", ha="center", va="center", fontsize=4, color="#e67e22", rotation=90)
    ax.set_xlim(-2, b.w + 2)
    ax.set_ylim(b.h + 2, -2)
    ax.set_aspect("equal")
    ax.set_title(f"{title}\nAssembly drawing, top side (blue dot = pin 1; on diodes and LEDs = cathode; dashed = do not fit)", fontsize=9)
    ax.set_xlabel("mm (origin top-left in this drawing; pick-and-place file uses bottom-left, Y up)", fontsize=6)
    ax.tick_params(labelsize=5)
    fig.tight_layout()
    fig.savefig(path)
    plt.close(fig)


def drc_report(b, path, errors, warnings, stats, skipped_labels):
    L = [f"{b.name} design-rule check (ccpcb independent checker)", "=" * 60, "",
         "Rules checked: copper clearance 0.20 mm (pad-pad 0.15 mm, inside a manufacturer land pattern 0.10 mm),",
         f"track width >= 0.20 mm, via 0.6/0.3 mm (ring 0.15 mm), drill-to-drill >= 0.25 mm, copper-to-edge >= {b.edge_clear} mm,",
         "copper-to-NPTH >= 0.25 mm, no copper in the antenna keep-out on any layer, no top-layer tracks under module bodies,",
         "full connectivity of every net (inner planes join their vias and through-hole pads).", "",
         "Statistics:"]
    for k, v in stats.items():
        L.append(f"  {k}: {v}")
    L.append("")
    L.append(f"Errors: {len(errors)}")
    L += ["  " + e for e in errors] or []
    L.append(f"Warnings: {len(warnings)}")
    L += ["  " + w for w in warnings]
    if skipped_labels:
        L.append(f"Silkscreen: no free space for labels {', '.join(skipped_labels)} (shown on the assembly drawing).")
    L += ["", "This check is independent of the router but is not a substitute for KiCad DRC plus the",
          "fabricator's DFM check. Open the .kicad_pcb in KiCad 7 or newer, press B (refill zones), then run DRC."]
    open(path, "w").write("\n".join(L) + "\n")
