import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle, FancyBboxPatch, Circle

P = 2.54
COLS, ROWS = 31, 29
W, H = COLS * P, ROWS * P
def xy(c, r): return c * P + P / 2, r * P + P / 2

FW, FH = 220, 100
fig = plt.figure(figsize=(FW / 25.4, FH / 25.4))
M = 8
ax = fig.add_axes([M / FW, (FH - M - H) / FH, W / FW, H / FH])
ax.set_xlim(0, W); ax.set_ylim(H, 0); ax.set_aspect("equal"); ax.axis("off")
ax.add_patch(Rectangle((0, 0), W, H, fc="#e8d9a8", ec="#7a6a3a", lw=1))
for c in range(COLS):
    for r in range(ROWS):
        ax.add_patch(Circle(xy(c, r), 0.42, fc="#b08a3a", ec="none"))
def line(pts, color, lw=1.0, ls="-", z=3):
    xs, ys = zip(*[xy(*p) for p in pts]); ax.plot(xs, ys, color=color, lw=lw, ls=ls, solid_capstyle="round", zorder=z)

# Heltec
c0 = 5
x0, y0 = xy(c0, 2)
ax.add_patch(FancyBboxPatch((x0 - 3.6, y0 - 1.3), 50.2, 25.5, boxstyle="round,pad=0.2", fc="#2b5d9b", ec="#173a66",
                            lw=1, alpha=0.30, zorder=2))
ax.add_patch(Rectangle((x0 + 13, y0 + 4), 22, 11, fc="#111", alpha=0.6, zorder=2))
ax.text(x0 + 24, y0 + 9.5, "Heltec V3\nOLED side up", ha="center", va="center", color="w", fontsize=6, weight="bold", zorder=4)
j3 = ["GND", "3V3", "3V3", "37", "46", "45", "42", "41", "40", "39", "38", "1", "2", "3", "4", "5", "6", "7"]
style = {"GND": "#000", "3V3": "#c62828", "2": "#1565c0", "3": "#1565c0", "4": "#1565c0", "5": "#1565c0",
         "6": "#1565c0", "7": "#1565c0"}
for i in range(18):
    for row in (2, 11):
        x, y = xy(c0 + i, row)
        ax.add_patch(Rectangle((x - 1.1, y - 1.1), 2.2, 2.2, fc="#222", ec="#000", lw=0.3, zorder=3))
    x, y = xy(c0 + i, 11)
    ax.text(x, y - 1.7, j3[i], ha="center", va="bottom", rotation=90, fontsize=4.3, zorder=4,
            color=style.get(j3[i], "#888"), weight="bold" if j3[i] in style else "normal")
ax.text(*xy(c0 + 18.2, 2), "J2: no wires", fontsize=5, va="center")
ax.text(*xy(c0 + 18.2, 11), "J3", fontsize=6.5, va="center", weight="bold")

GND, RED = "#000", "#c62828"
# GND: J3 pin 1 -> rail row 13 -> right edge col 29 -> rails rows 20 and 27
line([(c0, 11), (c0, 13)], GND, lw=1.5)
line([(c0, 13), (29, 13)], GND, lw=1.5)
for r in (20, 27):
    line([(2, r), (29, r)], GND, lw=1.5)
line([(29, 13), (29, 27)], GND, lw=1.5)
# 3V3: J3 pin 2 -> rail row 15, rail row 22, joined on col 1 (rails stop at col 27, clear of the GND joiner)
line([(c0 + 1, 11), (c0 + 1, 15)], RED, lw=2.8, z=8)          # INSULATED: it crosses the GND rail
line([(c0 + 1, 11.4), (c0 + 1, 14.6)], "white", lw=0.8, z=9)
for r in (15, 22):
    line([(1, r), (27, r)], RED, lw=2)
line([(1, 15), (1, 22)], RED, lw=2)
ax.text(*xy(29.7, 13), "GND", fontsize=4.6, va="center")
ax.text(*xy(29.7, 20), "GND", fontsize=4.6, va="center")
ax.text(*xy(29.7, 27), "GND", fontsize=4.6, va="center")
ax.text(*xy(27.3, 15), "3V3", fontsize=4.6, va="center", color=RED)
ax.text(*xy(27.3, 22), "3V3", fontsize=4.6, va="center", color=RED)

keys = {1: ("EMERGENCY", 4, 16, 4, "#d32f2f"), 2: ("NURSE", 12, 16, 5, "#1565c0"), 3: ("FOOD", 20, 16, 6, "#2e7d32"),
        4: ("CLEANER", 4, 23, 7, "#6a1b9a"), 5: ("KEY 5", 12, 23, 2, "#00838f"), 6: ("KEY 6", 20, 23, 3, "#8d5a2b")}
for k, (name, c, r, gpio, col) in keys.items():
    x, y = xy(c, r)
    ax.add_patch(Rectangle((x - 1.2, y - 1.2), 5 * P + 2.4, 2 * P + 2.4, fc="#e53935" if k == 1 else "#666",
                           ec="#000", lw=0.6, zorder=3))
    ax.add_patch(Circle((x + 2.5 * P, y + P), 2.7, fc="#ffcdd2" if k == 1 else "#ccc", ec="#000", lw=0.4, zorder=4))
    ax.text(x + 2.5 * P, y + P, str(k), ha="center", va="center", fontsize=7, weight="bold", zorder=5)
    for (lc, lr, lab) in ((c, r, "A"), (c + 5, r + 2, "B")):
        lx, ly = xy(lc, lr)
        ax.add_patch(Circle((lx, ly), 0.8, fc="#ffeb3b", ec="#000", lw=0.4, zorder=5))
        ax.text(lx - 1.6 if lab == "A" else lx, ly - (0 if lab == "A" else 1.7), lab, fontsize=4, ha="center",
                va="center", zorder=5, weight="bold")
    ax.text(x + 2 * P, y + 3 * P, f"{name} > GPIO{gpio}", ha="center", va="center", fontsize=3.7, color=col,
            weight="bold", zorder=5)
    line([(c, r), (c, r - 1)], RED, lw=1.4)                       # leg A to the 3V3 rail just above
    # 10k (standing) at c+6 and 103 at c+7, both from the leg-B node (row r+2) to the GND rail (row r+4)
    nb = r + 2
    line([(c + 5, nb), (c + 7, nb)], "#777", lw=1.6)              # short bare link: leg B - resistor - capacitor
    rx, ry = xy(c + 6, nb + 1)
    ax.add_patch(Rectangle((rx - 0.9, ry - 2.2), 1.8, 4.4, fc="#d2a679", ec="#5d4037", lw=0.5, zorder=5))
    for k2, cc in enumerate(("#8d6e63", "#000", "#ff9800")):
        ax.add_patch(Rectangle((rx - 0.9, ry - 1.3 + k2 * 0.9), 1.8, 0.45, fc=cc, ec="none", zorder=6))
    line([(c + 6, nb), (c + 6, nb + 2)], "#5d4037", lw=0.6, z=4)
    cx, cy = xy(c + 7, nb + 1)
    ax.add_patch(Circle((cx, cy), 1.25, fc="#fbc02d", ec="#8a6d00", lw=0.5, zorder=5))
    ax.text(cx, cy, "103", fontsize=2.6, ha="center", va="center", zorder=6)
    line([(c + 7, nb), (c + 7, nb + 2)], "#8a6d00", lw=0.6, z=4)
    pin = c0 + j3.index(str(gpio))
    line([(c + 5, nb), (pin, 11)], col, lw=0.9, z=7)              # insulated key wire

tx = M + W + 6
def T(y, s, **kw): fig.text(tx / FW, 1 - y / FH, s, fontsize=kw.pop("fs", 6), va="top", **kw)
T(7, "CareConnect patient key board on zero PCB  (v2: with 10 kOhm + 103)", fs=7.5, weight="bold")
T(12, "Top view (parts side). Wires on the underside, drawn as seen from above.")
T(17, "Each key, exactly like this:", weight="bold")
T(21, "   3V3 rail -- leg A  [key]  leg B --+-- insulated wire to its J3 GPIO pin")
T(24.5, "                                                   +-- 10 kOhm (brown-black-orange) -- GND rail")
T(28, "                                                   +-- 103 capacitor -- GND rail")
T(33, "Red = 3V3: rails are bare wire; each rail goes to leg A of its keys. The link from", color=RED)
T(36.5, "J3 pin 2 down to the rail (red with white line) must be INSULATED: it crosses GND.", color=RED, weight="bold")
T(40.5, "Black = GND (bare wire): J3 pin 1 to the three GND rails, joined on the right edge.")
T(44, "Grey = short bare link joining leg B, the resistor and the capacitor.", color="#555")
T(47.5, "Coloured = insulated key wires. Solder only the two ends; they may cross underneath.")
T(52.5, "Use the DIAGONAL legs A and B. The other two legs are joined to A or B inside the", weight="bold")
T(56, "button: solder them to the board only to hold it, and never wire to them.")
T(61.5, "Leave unwired: J3 pin 4 (GPIO37), pin 12 (GPIO1), and every J2 pin.")
T(65, "Bare 3V3 and GND wires never share a hole and never cross.")
T(71, "Before power-on: 3V3 to GND must NOT beep. Each GPIO pin to 3V3 beeps only while")
T(75, "its key is pressed. Each GPIO pin to GND: about 10 kOhm on the meter.")
T(81, f"Printed at 100 % (actual size) the board is {W:.0f} x {H:.0f} mm ({COLS} x {ROWS} holes).")
T(85, "Check the strips line up with your Heltec (expected 9 holes apart) before soldering.")
fig.savefig("patient_zero_pcb_layout_v2.pdf")
fig.savefig("patient_zero_pcb_layout_v2.png", dpi=240)
