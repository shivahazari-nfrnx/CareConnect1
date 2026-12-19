import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle, FancyBboxPatch, Circle

P = 2.54
COLS, ROWS = 30, 29
W, H = COLS * P, ROWS * P
def xy(c, r): return c * P + P / 2, r * P + P / 2

FW, FH = 210, 100                 # mm; the board is drawn at 1:1 scale when printed at 100 %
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

# Heltec on two 18-pin female strips, rows 2 (J2) and 11 (J3)
c0 = 5
x0, y0 = xy(c0, 2)
ax.add_patch(FancyBboxPatch((x0 - 3.6, y0 - 1.3), 50.2, 25.5, boxstyle="round,pad=0.2", fc="#2b5d9b", ec="#173a66",
                            lw=1, alpha=0.30, zorder=2))
ax.add_patch(Rectangle((x0 + 13, y0 + 5), 22, 11.5, fc="#111", alpha=0.6, zorder=2))
ax.text(x0 + 24, y0 + 10.7, "Heltec V3\nOLED side up", ha="center", va="center", color="w", fontsize=6, weight="bold", zorder=4)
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

# rails: GND row 14 (optional 103 only), 3V3 rows 15 and 22, joined at column 1
line([(c0, 11), (c0, 13)], "#000", lw=1.3)
line([(2, 13), (27, 13)], "#000", lw=1.2, ls=(0, (2, 1.5)))
line([(c0 + 1, 11), (c0 + 1, 15)], "#c62828", lw=2)
line([(1, 15), (27, 15)], "#c62828", lw=2)
line([(1, 22), (27, 22)], "#c62828", lw=2)
line([(1, 15), (1, 22)], "#c62828", lw=2)
ax.text(*xy(27.3, 13), "GND rail", fontsize=4.6, va="center")
ax.text(*xy(27.3, 15.1), "3V3", fontsize=4.6, va="center", color="#c62828")
ax.text(*xy(27.3, 22), "3V3", fontsize=4.6, va="center", color="#c62828")

keys = {1: ("EMERGENCY", 5, 17, 4, "#d32f2f"), 2: ("NURSE", 13, 17, 5, "#1565c0"), 3: ("FOOD", 21, 17, 6, "#2e7d32"),
        4: ("CLEANER", 5, 24, 7, "#6a1b9a"), 5: ("KEY 5", 13, 24, 2, "#00838f"), 6: ("KEY 6", 21, 24, 3, "#8d5a2b")}
for k, (name, c, r, gpio, col) in keys.items():
    x, y = xy(c, r)
    ax.add_patch(Rectangle((x - 1.2, y - 1.2), 5 * P + 2.4, 2 * P + 2.4, fc="#e53935" if k == 1 else "#666",
                           ec="#000", lw=0.6, zorder=3))
    ax.add_patch(Circle((x + 2.5 * P, y + P), 2.9, fc="#ffcdd2" if k == 1 else "#ccc", ec="#000", lw=0.4, zorder=4))
    ax.text(x + 2.5 * P, y + P, str(k), ha="center", va="center", fontsize=7, weight="bold", zorder=5)
    for (lc, lr, lab) in ((c, r, "A"), (c + 5, r + 2, "B")):
        lx, ly = xy(lc, lr)
        ax.add_patch(Circle((lx, ly), 0.8, fc="#ffeb3b", ec="#000", lw=0.4, zorder=5))
        ax.text(lx + (-1.6 if lab == "A" else 1.6), ly, lab, fontsize=4, ha="center", va="center", zorder=5, weight="bold")
    ax.text(x + 2.5 * P, y + 2 * P + 2.2, f"{name}  ->  GPIO {gpio}", ha="center", va="top", fontsize=4.6, color=col,
            weight="bold")
    line([(c, r), (c, r - 2)], "#c62828", lw=1.4)                  # leg A up to its 3V3 rail
    pin = c0 + j3.index(str(gpio))
    line([(c + 5, r + 2), (pin, 11)], col, lw=0.9, z=6)            # insulated wire, soldered only at the ends

# right-hand notes
tx = M + W + 6
def T(y, s, **kw): fig.text(tx / FW, 1 - y / FH, s, fontsize=kw.pop("fs", 6), va="top", **kw)
T(8, "CareConnect patient key board on zero PCB", fs=8, weight="bold")
T(13, "Top view (parts side). Wires are on the underside, drawn as seen from above.")
T(16, "Keep one empty row between the GND and 3V3 rails so solder cannot bridge them.", color="#555")
T(19, "Red = 3V3: bare tinned wire. J3 pin 2 to the rails, rails to leg A of every key.", color="#c62828")
T(23.5, "Coloured = key wires: insulated wire from leg B (the diagonal leg)")
T(27, "to its J3 pin. Solder only the two ends; wires may cross underneath.")
T(31.5, "Dashed = GND rail, only if you fit the optional 103 capacitors")
T(35, "(one from each key's J3 pin to the GND rail).")
T(41, "Leave unwired: J3 pin 4 (GPIO37) and pin 12 (GPIO1) read the battery,")
T(44.5, "and every J2 pin (5V, Ve, RST, GPIO0 ...).")
T(50, "Keys switch the pin to 3V3. No resistors: the firmware turns on the pull-downs.")
T(56, "Use the diagonal legs A and B of each 4-leg button. Solder the other two legs")
T(59.5, "to the board only to hold the button: no wire goes to them.")
T(65.5, "Before soldering the strips: push the Heltec into them on the board and")
T(69, "check the two rows line up (expected 9 holes apart). Check that the labels")
T(72.5, "printed on your Heltec match J3 (GND, 3V3 ... 2, 3, 4, 5, 6, 7).")
T(78.5, f"Printed at 100 % (actual size) the board is {W:.0f} x {H:.0f} mm ({COLS} x {ROWS} holes):")
T(82, "lay the zero PCB on the print to mark where to cut and where parts go.")
fig.savefig("patient_zero_pcb_layout.pdf")
fig.savefig("patient_zero_pcb_layout.png", dpi=240)
