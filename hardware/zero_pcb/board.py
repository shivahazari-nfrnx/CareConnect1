"""CareConnect patient device on the user's zero PCB: top (parts) view and bottom (solder) view, on the hole grid."""
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle, FancyBboxPatch, Circle, Polygon, Ellipse

P = 2.54
NC, NR = 38, 56                       # holes on the user's board (about 97 x 142 mm)
def H(c, r): return (c + 0.5) * P, (r + 0.5) * P

# ---------------- design (top view, hole coordinates) ----------------
J3C, J2C, PIN1R = 25, 34, 2           # J3 strip col 25, J2 strip col 34, pin 1 at row 2 (pin n at row n+1)
def j3(n): return (J3C, PIN1R + n - 1)
KEY_ROWS = [12, 19, 26, 33, 40, 47]   # button centre rows (top view, top to bottom = K1..K6)
KEYS = [("K1", "EMERGENCY", 15, "GPIO4"), ("K2", "NURSE", 16, "GPIO5"), ("K3", "FOOD", 17, "GPIO6"),
        ("K4", "CLEANER", 18, "GPIO7"), ("K5", "KEY 5", 13, "GPIO2"), ("K6", "KEY 6", 14, "GPIO3")]
WCOL = ["#d32f2f", "#1565c0", "#2e7d32", "#6a1b9a", "#00838f", "#8d5a2b"]
RAIL3, RAILG = 2, 16
BAT = (20, 28, 33, 49)                # battery cols 20..33, rows 28..49 (top side, foam tape)
SW = [(36, 30), (36, 31), (36, 32)]   # slide switch pins

def legs(r):  # A (upper-left), B (lower-right), and the two unused legs
    return dict(A=(4, r - 1), B=(9, r + 1), U1=(9, r - 1), U2=(4, r + 1))

def draw_board(ax, flip, title):
    def X(c, r):
        x, y = H(c, NR - 1 - r) if flip else H(c, r)
        return x, y
    W, Hh = NC * P, NR * P
    ax.set_xlim(-30, W + 22); ax.set_ylim(Hh + 14, -14); ax.set_aspect("equal"); ax.axis("off")
    ax.add_patch(Rectangle((-1.5, -1.5), W + 3, Hh + 3, fc="#c8823c" if not flip else "#b8722e", ec="#6d4520", lw=1.2))
    for c in range(NC):
        for r in range(NR):
            x, y = X(c, r)
            if flip:
                ax.add_patch(Rectangle((x - 0.85, y - 0.85), 1.7, 1.7, fc="#e6d3b3", ec="none", alpha=0.55))
            ax.add_patch(Circle((x, y), 0.38 if flip else 0.45, fc="#4e342e" if flip else "#2b1a0e", ec="none"))
    ax.text(W / 2, -7, title, ha="center", fontsize=12, weight="bold")
    return X

def line(ax, X, pts, color, lw, z=6, ls="-", alpha=1):
    xs, ys = zip(*[X(*p) for p in pts]); ax.plot(xs, ys, color=color, lw=lw, solid_capstyle="round", zorder=z, ls=ls, alpha=alpha)
def joint(ax, X, c, r, z=7):
    x, y = X(c, r); ax.add_patch(Circle((x, y), 1.15, fc="#b0bec5", ec="#37474f", lw=0.7, zorder=z))

# ======================= TOP VIEW =======================
fig = plt.figure(figsize=(16.5, 11.7))      # A3 landscape
ax = fig.add_axes([0.0, 0.02, 0.56, 0.95])
X = draw_board(ax, False, "TOP VIEW – parts side")

# Heltec on strips
for n in range(1, 19):
    for col in (J3C, J2C):
        x, y = X(col, PIN1R + n - 1)
        ax.add_patch(Rectangle((x - 1.25, y - 1.25), 2.5, 2.5, fc="#111", ec="#000", lw=0.3, zorder=3))
cx0, cy0 = X(J3C, PIN1R); cx1, cy1 = X(J2C, PIN1R + 17)
hx0, hx1 = cx0 - 1.3, cx1 + 1.3
hy0, hy1 = cy0 - 3.6, cy1 + 3.6
ax.add_patch(FancyBboxPatch((hx0, hy0), hx1 - hx0, hy1 - hy0, boxstyle="round,pad=0.4", fc="#1b5e20", ec="#0b3d0b", lw=1, zorder=8, alpha=0.93))
ax.add_patch(Rectangle((hx0 + 3, hy0 + 9), hx1 - hx0 - 6, 14, fc="#0a0a0a", ec="#444", lw=0.8, zorder=9))
ax.text((hx0 + hx1) / 2, hy0 + 16, "OLED\n0.96\"", ha="center", va="center", color="#80deea", fontsize=7, zorder=10)
ax.add_patch(Rectangle(((hx0 + hx1) / 2 - 4.5, hy0 - 1.8), 9, 4, fc="#b0bec5", ec="#546e7a", lw=0.8, zorder=10))
ax.text((hx0 + hx1) / 2, hy0 - 4, "USB-C (charge / flash)", ha="center", fontsize=6.5, zorder=10)
ax.add_patch(Rectangle(((hx0 + hx1) / 2 - 5, hy0 + 27), 10, 10, fc="#9e9e9e", ec="#424242", lw=0.6, zorder=9))
ax.text((hx0 + hx1) / 2, hy0 + 32, "ESP32-S3\n+ SX1262", ha="center", va="center", fontsize=5.5, zorder=10)
ax.text((hx0 + hx1) / 2, hy1 - 3, "Heltec V3", ha="center", color="white", fontsize=7, weight="bold", zorder=10)
ipx, ipy = hx1 - 2.5, hy1 - 6
ax.add_patch(Circle((ipx, ipy), 1.2, fc="#ffd54f", ec="#795548", zorder=10))
ax.plot([ipx, NC * P + 4, NC * P + 4], [ipy, ipy, 14], color="#424242", lw=1.6, zorder=10)
ax.add_patch(Rectangle((NC * P + 2.5, -8), 3, 22, fc="#212121", zorder=10))
ax.text(NC * P + 7, 2, "868 MHz\nantenna\n(on the\nHeltec\nIPEX)", fontsize=6, va="center")
ax.text(X(J3C, 0)[0] - 1.5, X(0, 21)[1] + 1.5, "J3", fontsize=8, weight="bold", ha="center")
ax.text(X(J2C, 0)[0] + 1.5, X(0, 21)[1] + 1.5, "J2", fontsize=8, weight="bold", ha="center")

# buttons, resistors, capacitors (top side)
for (kid, name, pin, gpio), r, wc in zip(KEYS, KEY_ROWS, WCOL):
    L = legs(r)
    x0, y0 = X(4, r - 1); x1, y1 = X(9, r + 1)
    ax.add_patch(Rectangle((x0 - 0.3, y0 - 0.3 - 1.7), x1 - x0 + 0.6, y1 - y0 + 0.6 + 3.4, fc="#263238", ec="#000", lw=0.8, zorder=8))
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    ax.add_patch(Circle((cx, cy), 4.6, fc="#e53935" if kid == "K1" else "#eceff1", ec="#37474f", lw=0.8, zorder=9))
    ax.text(cx, cy, kid[1], ha="center", va="center", fontsize=10, weight="bold", zorder=10,
            color="white" if kid == "K1" else "#263238")
    ax.text(-4, cy, f"{kid}\n{name}", ha="right", va="center", fontsize=6.3, color=wc, weight="bold")
    for lab in ("A", "B"):
        lx, ly = X(*L[lab]); ax.add_patch(Circle((lx, ly), 0.8, fc="#ffeb3b", ec="#000", lw=0.4, zorder=11))
        ax.text(lx + (-1.8 if lab == "A" else 1.8), ly, lab, fontsize=5.5, ha="center", va="center", weight="bold", zorder=11)
    # 10k resistor flat, (11, r+1) -> (16, r+1)
    a, b = X(11, r + 1), X(16, r + 1)
    ax.plot([a[0], b[0]], [a[1], b[1]], color="#9e9e9e", lw=1, zorder=8)
    rx = (a[0] + b[0]) / 2
    ax.add_patch(FancyBboxPatch((rx - 3.2, a[1] - 1.1), 6.4, 2.2, boxstyle="round,pad=0.3", fc="#d7b98e", ec="#6d4c41", lw=0.6, zorder=9))
    for k, col in enumerate(("#6d4c41", "#000", "#ff9800", "#c9a227")):
        ax.add_patch(Rectangle((rx - 2.3 + k * 1.3, a[1] - 1.1), 0.5, 2.2, fc=col, zorder=10))
    # 103 capacitor (11, r+2) -> (13, r+2)
    c1, c2 = X(11, r + 2), X(13, r + 2)
    ax.plot([c1[0], c2[0]], [c1[1], c2[1]], color="#9e9e9e", lw=1, zorder=8)
    ax.add_patch(Ellipse(((c1[0] + c2[0]) / 2, c1[1] + 0.1), 4.4, 3.2, fc="#f9a825", ec="#8d6e00", lw=0.6, zorder=9))
    ax.text((c1[0] + c2[0]) / 2, c1[1] + 0.1, "103", fontsize=4.2, ha="center", va="center", zorder=10)
ax.text(X(11, 8)[0], X(0, 8)[1], "10 kΩ (brown-black-orange)\n+ 103 per key", fontsize=6.3, color="#4e342e",
        bbox=dict(fc="white", ec="none", alpha=0.85, pad=1), zorder=11)

# battery + switch
bx0, by0 = X(BAT[0], BAT[1]); bx1, by1 = X(BAT[2], BAT[3])
ax.add_patch(FancyBboxPatch((bx0, by0), bx1 - bx0, by1 - by0, boxstyle="round,pad=0.8", fc="#b0bec5", ec="#455a64", lw=1, zorder=8))
ax.text((bx0 + bx1) / 2, (by0 + by1) / 2, "BT1\nLi-ion 3.7 V\n1000 mAh\n(Witty Fox)\n\nfoam tape,\nfit LAST", ha="center", va="center",
        fontsize=7.5, zorder=9)
for (c, r) in SW:
    joint(ax, X, c, r, z=8)
sx0, sy0 = X(36, 30); sx1, sy1 = X(36, 32)
ax.add_patch(Rectangle((sx0 - 2.2, sy0 - 2.5), 4.4, sy1 - sy0 + 5, fc="#37474f", ec="#000", zorder=9))
ax.add_patch(Rectangle((sx0 + 1.5, sy0 + 0.5), 2.5, 2.2, fc="#eceff1", ec="#000", zorder=10))
ax.text(sx0 + 5, sy0 + 2.5, "SW7\nON/OFF", fontsize=6, va="center")
# battery leads (top side): + red via SW7, - black, both to the Heltec battery socket (under the Heltec)
bp = X(32, 28); bm = X(28, 28)
hb = X(0, 20.2)[1]
ax.plot([bp[0], bp[0], X(35, 26)[0], X(35, 26)[0], sx0 - 2.2], [bp[1], X(0, 26)[1], X(0, 26)[1], sy0, sy0],
        color="#d32f2f", lw=2, zorder=10)
ax.plot([sx0 - 2.2, X(35, 33.5)[0], X(35, 33.5)[0]], [sy1, sy1, sy1], color="#d32f2f", lw=0, zorder=10)
ax.plot([sx0, sx0, X(31, 22)[0], X(31, 22)[0]], [sy1 + 2.5, X(0, 34)[1], X(0, 34)[1], X(0, 34)[1]], lw=0)
ax.plot([sx0 + 2.2, X(37.3, 0)[0], X(37.3, 0)[0], X(31, 0)[0], X(31, 0)[0]],
        [sy1, sy1, X(0, 22)[1], X(0, 22)[1], hb], color="#d32f2f", lw=2, zorder=10)
ax.plot([bm[0], bm[0], X(30, 0)[0], X(30, 0)[0]], [bm[1], X(0, 24)[1], X(0, 24)[1], hb], color="#212121", lw=2, zorder=10)
ax.text(X(26.5, 0)[0], X(0, 25.6)[1], "SH1.25 lead to the Heltec battery\nsocket (under the Heltec).\nCheck + / − with a meter first!",
        fontsize=6, ha="center", color="#b71c1c", zorder=11, bbox=dict(fc="white", ec="none", alpha=0.85, pad=1))
# legend (right)
lx = 0.58
def T(y, s, **kw): fig.text(lx, y, s, fontsize=kw.pop("fs", 9), va="top", **kw)
T(0.955, "CareConnect patient device", fs=15, weight="bold")
T(0.935, "Zero PCB build – Rev A (14 Nov 2026)", fs=10)
T(0.905, "Top side (parts)", fs=11, weight="bold")
items = ["• Heltec V3 plugs into two 18-pin female strips",
         "  (J3 left, J2 right, 9 holes apart). USB-C faces the",
         "  top edge so it can be charged from outside the box.",
         "• 6 × 12×12 mm keys. Wire only the diagonal legs",
         "  A (upper-left) and B (lower-right).",
         "• Per key: 10 kΩ resistor + 103 capacitor, lying",
         "  flat to the right of the key.",
         "• BT1 battery on foam tape in the free area below",
         "  the Heltec; fit it after all soldering.",
         "• SW7 ON/OFF in the battery + lead (optional).",
         "• Antenna on the Heltec IPEX socket, to the box edge."]
for i, s in enumerate(items):
    T(0.885 - i * 0.017, s, fs=8.6)
T(0.68, "Check before plugging in the Heltec", fs=11, weight="bold")
chk = ["1. 3V3 to GND: no beep.", "2. Each J3 key pin to GND: ~10 kΩ.",
       "3. Each key pin beeps to 3V3 only while its key is pressed.",
       "4. Neighbouring header pins never beep to each other.",
       "5. Battery lead: + pin shows +3.7…4.2 V."]
for i, s in enumerate(chk):
    T(0.66 - i * 0.017, s, fs=8.6)
T(0.55, "Pin map (J3 of the Heltec V3)", fs=11, weight="bold")
pm = [("J3-1", "GND", "→ GND rail"), ("J3-2", "3V3", "→ 3V3 rail"), ("J3-13", "GPIO2", "→ K5"), ("J3-14", "GPIO3", "→ K6"),
      ("J3-15", "GPIO4", "→ K1 EMERGENCY"), ("J3-16", "GPIO5", "→ K2 NURSE"), ("J3-17", "GPIO6", "→ K3 FOOD"),
      ("J3-18", "GPIO7", "→ K4 CLEANER"), ("J3-4, J3-12", "GPIO37, GPIO1", "battery sense: no wire"), ("J2", "all", "no wire")]
for i, (a, b, c) in enumerate(pm):
    fig.text(lx, 0.53 - i * 0.017, a, fontsize=8.6, va="top", weight="bold")
    fig.text(lx + 0.09, 0.53 - i * 0.017, b, fontsize=8.6, va="top")
    fig.text(lx + 0.19, 0.53 - i * 0.017, c, fontsize=8.6, va="top")
T(0.33, "Verify on your Heltec", fs=11, weight="bold", color="#b71c1c")
vv = ["Plug the Heltec in with USB-C to the top edge and read",
      "the pin names printed on it. This drawing assumes J3 is",
      "the LEFT strip with GND at the top. If yours differs,",
      "keep every connection by pin NAME (table above).",
      "Never power it up before the checks are done."]
for i, s in enumerate(vv):
    T(0.31 - i * 0.017, s, fs=8.6, color="#b71c1c")
T(0.2, "Board: your 38 × 56-hole zero PCB (~97 × 142 mm).", fs=8.6)
T(0.183, "Needs a box of about 150 × 100 × 40 mm.", fs=8.6)
fig.savefig("board_top.png", dpi=170)
plt.close(fig)

# ======================= BOTTOM VIEW =======================
fig = plt.figure(figsize=(16.5, 11.7))
ax = fig.add_axes([0.0, 0.02, 0.56, 0.95])
X = draw_board(ax, True, "BOTTOM VIEW – solder side (board turned over top-to-bottom)")
BARE = "#607d8b"
# joints: strips, keys, R, C, switch
for n in range(1, 19):
    for col in (J3C, J2C):
        joint(ax, X, col, PIN1R + n - 1)
names = ["GND", "3V3", "3V3", "37", "46", "45", "42", "41", "40", "39", "38", "1", "2", "3", "4", "5", "6", "7"]
for n, nm in enumerate(names, 1):
    x, y = X(J3C, PIN1R + n - 1)
    key = nm in ("GND", "3V3", "2", "3", "4", "5", "6", "7")
    ax.text(x + 2.2, y, ("GPIO" + nm) if nm.isdigit() and key else nm, fontsize=6.2, ha="left", va="center",
            color="#b71c1c" if nm == "3V3" else "#000" if nm == "GND" else "#0d47a1" if key else "#9e9e9e",
            weight="bold" if key else "normal", zorder=12)
xg, yg = X(J3C, PIN1R)
ax.text(xg, yg + 3.2, "J3", fontsize=8, weight="bold", ha="center"); ax.text(X(J2C, 0)[0], yg + 3.2, "J2 (no wires)", fontsize=7, ha="center")
for (kid, name, pin, gpio), r, wc in zip(KEYS, KEY_ROWS, WCOL):
    L = legs(r)
    for k in ("A", "B", "U1", "U2"):
        joint(ax, X, *L[k])
    for p in ((11, r + 1), (16, r + 1), (11, r + 2), (13, r + 2)):
        joint(ax, X, *p)
    # bare links on this side
    line(ax, X, [L["A"], (RAIL3, r - 1)], BARE, 3.2)                         # A -> 3V3 rail
    line(ax, X, [L["B"], (11, r + 1), (11, r + 2)], BARE, 3.2)               # B - R - C node
    line(ax, X, [(13, r + 2), (RAILG, r + 2)], BARE, 3.2)                    # C -> GND rail
    # insulated key wire: node (10, r+1) -> J3 pin
    jc, jr = j3(pin)
    mid = 21 + KEYS.index((kid, name, pin, gpio)) * 0.6
    line(ax, X, [(10, r + 1), (10, r + 0.3), (mid, r + 0.3), (mid, jr), (jc, jr)], wc, 2.6, z=9)
    xa, ya = X(*L["A"]); ax.text(xa - 1.8, ya, "A", fontsize=5.5, ha="center", va="center", weight="bold", zorder=12)
    xb, yb = X(*L["B"]); ax.text(xb + 1.6, yb + 1.2, "B", fontsize=5.5, ha="center", va="center", weight="bold", zorder=12)
    ax.text(-4, X(0, r)[1], f"{kid}", ha="right", va="center", fontsize=7, color=wc, weight="bold")
# rails (bare)
line(ax, X, [(RAIL3, 10), (RAIL3, 48)], "#c62828", 4.2, z=8, alpha=0.75)
line(ax, X, [(RAILG, 10), (RAILG, 50)], "#263238", 4.2, z=8, alpha=0.75)
for r in list(range(10, 49, 4)) + [k - 1 for k in KEY_ROWS]:
    joint(ax, X, RAIL3, r, z=8)
for r in list(range(10, 51, 4)) + [k + 2 for k in KEY_ROWS]:
    joint(ax, X, RAILG, r, z=8)
xr, yr = X(RAIL3, 30); ax.text(xr - 1.5, yr, "3V3 rail (bare)", fontsize=7, ha="center", va="center", rotation=90,
                              color="#b71c1c", weight="bold", zorder=12, bbox=dict(fc="white", ec="none", pad=0.6))
xr, yr = X(RAILG, 30); ax.text(xr + 1.5, yr, "GND rail (bare)", fontsize=7, ha="center", va="center", rotation=90,
                              weight="bold", zorder=12, bbox=dict(fc="white", ec="none", pad=0.6))
# insulated feeds from J3
line(ax, X, [(RAIL3, 10), (RAIL3, 8), (19, 8), (19, j3(2)[1]), j3(2)], "#ff1744", 2.8, z=10)
line(ax, X, [(RAILG, 10), (RAILG, 6), (22.5, 6), (22.5, j3(1)[1]), j3(1)], "#000000", 2.8, z=10)
ax.text(X(12, 8)[0], X(0, 8)[1] - 1.6, "red insulated: 3V3 rail → J3 3V3", fontsize=6, color="#b71c1c", zorder=12,
        bbox=dict(fc="white", ec="none", pad=0.5, alpha=0.9))
ax.text(X(17, 6)[0], X(0, 6)[1] - 1.6, "black insulated: GND rail → J3 GND", fontsize=6, zorder=12,
        bbox=dict(fc="white", ec="none", pad=0.5, alpha=0.9))
for (c, r) in SW:
    joint(ax, X, c, r)

lx = 0.58
T(0.955, "CareConnect patient device", fs=15, weight="bold")
T(0.935, "Zero PCB build – Rev A, solder side", fs=10)
T(0.905, "What goes on this side", fs=11, weight="bold")
items = [("Grey = bare tinned wire / solder links", "#455a64"),
         ("  • 3V3 rail (left) and GND rail (right of the keys)", "#455a64"),
         ("  • leg A → 3V3 rail", "#455a64"),
         ("  • leg B → resistor → capacitor (one node)", "#455a64"),
         ("  • capacitor → GND rail", "#455a64"),
         ("Coloured = insulated wire, solder only the ends", "#000"),
         ("  • each key node → its J3 GPIO pin", "#000"),
         ("  • red: 3V3 rail → J3 pin 2 (3V3)", "#b71c1c"),
         ("  • black: GND rail → J3 pin 1 (GND)", "#000")]
for i, (s, c) in enumerate(items):
    T(0.885 - i * 0.017, s, fs=8.6, color=c)
T(0.70, "Key wires", fs=11, weight="bold")
for i, ((kid, name, pin, gpio), wc) in enumerate(zip(KEYS, WCOL)):
    T(0.68 - i * 0.017, f"{kid} {name:<10}  →  J3-{pin}  {gpio}", fs=8.8, color=wc, family="monospace")
T(0.56, "Rules", fs=11, weight="bold")
rules = ["• Bare 3V3 and GND wires never touch or cross.",
         "• Insulated wires may cross anything.",
         "• No solder between neighbouring header pins.",
         "• Leave J3 pins 3–12 and all of J2 unwired.",
         "• Unused key legs: solder for strength only.",
         "• Keep joints small and shiny: 2–3 s per joint."]
for i, s in enumerate(rules):
    T(0.54 - i * 0.017, s, fs=8.6)
T(0.40, "Mirror warning", fs=11, weight="bold", color="#b71c1c")
mw = ["This side is the top view turned over top-to-bottom",
      "(as in your photo): keys K1 at the BOTTOM, header",
      "strips at the bottom right. Mark J3's GND pin with",
      "a marker before you start."]
for i, s in enumerate(mw):
    T(0.38 - i * 0.017, s, fs=8.6, color="#b71c1c")
fig.savefig("board_bottom.png", dpi=170)
plt.close(fig)
print("ok")
