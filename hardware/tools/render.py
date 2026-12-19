"""Quick review renders of a board (placement and routing)."""
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle, Circle, FancyBboxPatch

COL = {"F.Cu": "#c0392b", "In1.Cu": "#7f8c8d", "In2.Cu": "#8e44ad", "B.Cu": "#2471a3"}


def draw(board, path, layers=("F.Cu", "B.Cu"), show_courtyard=True, title=None, dpi=200):
    s = 0.33
    fig, ax = plt.subplots(figsize=(board.w * s, board.h * s + 0.6))
    ax.add_patch(Rectangle((0, 0), board.w, board.h, fill=True, fc="#0b3d20", ec="#f1c40f", lw=1.2, zorder=0))
    for (x1, y1, x2, y2) in board.all_keepouts():
        ax.add_patch(Rectangle((x1, y1), x2 - x1, y2 - y1, fill=True, fc="#f39c12", alpha=0.18, hatch="//", ec="#f39c12", zorder=1))
    for t in board.tracks:
        x1, y1, x2, y2, w, l, net = t
        if l in layers:
            ax.plot([x1, x2], [y1, y2], color=COL[l], lw=w * s * 72, solid_capstyle="round", alpha=0.85, zorder=3 if l == "F.Cu" else 2)
    for c in board.comps:
        for p in c.abs_pads():
            col = "#e5b80b" if p["kind"] != "smd" else ("#d35400" if "F.Cu" in p["layers"] else "#1f618d")
            if p["shape"] == "circle":
                ax.add_patch(Circle((p["x"], p["y"]), p["w"] / 2, fc=col, ec="none", zorder=4))
            else:
                ax.add_patch(Rectangle((p["x"] - p["w"] / 2, p["y"] - p["h"] / 2), p["w"], p["h"], fc=col, ec="none", zorder=4))
            if p["drill"]:
                d = p["drill"] if not isinstance(p["drill"], tuple) else min(p["drill"])
                ax.add_patch(Circle((p["x"], p["y"]), d / 2, fc="black", zorder=5))
        for (x, y, d) in c.holes():
            ax.add_patch(Circle((x, y), d / 2, fc="black", ec="white", lw=0.3, zorder=5))
        if show_courtyard:
            x1, y1, x2, y2 = c.courtyard()
            ax.add_patch(Rectangle((x1, y1), x2 - x1, y2 - y1, fill=False, ec="#ecf0f1" if not c.dnp else "#95a5a6",
                                   lw=0.4, ls="--" if c.dnp else "-", zorder=6))
            ax.text((x1 + x2) / 2, (y1 + y2) / 2, c.ref, color="white", fontsize=4.2, ha="center", va="center", zorder=7)
    for v in board.vias:
        ax.add_patch(Circle((v[0], v[1]), v[2] / 2, fc="#bdc3c7", ec="none", zorder=5))
        ax.add_patch(Circle((v[0], v[1]), v[3] / 2, fc="black", zorder=6))
    ax.set_xlim(-1, board.w + 1)
    ax.set_ylim(board.h + 1, -1)
    ax.set_aspect("equal")
    ax.set_title(title or f"{board.name} ({board.w:.0f} x {board.h:.0f} mm)", fontsize=8)
    ax.tick_params(labelsize=5)
    fig.tight_layout()
    fig.savefig(path, dpi=dpi)
    plt.close(fig)
