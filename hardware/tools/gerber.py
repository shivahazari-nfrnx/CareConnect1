"""Fabrication outputs: Gerber X2 (RS-274X), Excellon drill, silkscreen text, plane layers with antipads and thermals."""
import datetime
import math
import os

from matplotlib.font_manager import FontProperties
from matplotlib.textpath import TextPath

import geom
from board import LAYERS

SOFT = "CareConnect ccpcb,0.2"
FONT = FontProperties(family="DejaVu Sans", weight="bold")


class Gerber:
    def __init__(self, board, function, polarity="Positive"):
        self.b = board
        self.lines = []
        self.aps = {}
        self.body = []
        self.function, self.polarity = function, polarity
        self.cur_ap = None
        self.pol = "D"

    # coordinates: board mm, Y down -> Gerber mm, Y up
    def c(self, x, y):
        return f"X{int(round(x * 1e6))}Y{int(round((self.b.h - y) * 1e6))}"

    def ap(self, kind, *dims):
        key = (kind,) + tuple(round(d, 4) for d in dims)
        if key not in self.aps:
            self.aps[key] = 10 + len(self.aps)
        return self.aps[key]

    def use(self, d):
        if d != self.cur_ap:
            self.body.append(f"D{d}*")
            self.cur_ap = d

    def polarity_(self, p):
        if p != self.pol:
            self.body.append(f"%LP{p}*%")
            self.pol = p

    def flash(self, d, x, y):
        self.use(d)
        self.body.append(self.c(x, y) + "D03*")

    def line(self, width, pts):
        self.use(self.ap("C", width))
        self.body.append(self.c(*pts[0]) + "D02*")
        for p in pts[1:]:
            self.body.append(self.c(*p) + "D01*")

    def region(self, pts):
        self.body.append("G36*")
        self.body.append(self.c(*pts[0]) + "D02*")
        for p in pts[1:]:
            self.body.append(self.c(*p) + "D01*")
        if pts[0] != pts[-1]:
            self.body.append(self.c(*pts[0]) + "D01*")
        self.body.append("G37*")

    # pads ---------------------------------------------------------------
    def pad(self, p, grow=0.0):
        x, y, w, h = p["x"], p["y"], p["w"] + 2 * grow, p["h"] + 2 * grow
        sh = p["shape"]
        if sh == "circle":
            self.flash(self.ap("C", w), x, y)
        elif sh == "oval":
            self.flash(self.ap("O", w, h), x, y)
        elif sh == "roundrect":
            r = min(p["rratio"] * min(p["w"], p["h"]) + grow, min(w, h) / 2)
            self.region(roundrect(x, y, w, h, r))
        else:
            self.flash(self.ap("R", w, h), x, y)

    def text(self, x, y, s, size, rot=0, mirror=False):
        for poly, clear in text_polys(s, x, y, size, rot, mirror):
            self.polarity_("C" if clear else "D")
            self.region(poly)
        self.polarity_("D")

    def write(self, path):
        now = datetime.datetime(2026, 11, 6, 12, 0).strftime("%Y-%m-%dT%H:%M:%S+05:30")
        h = [f"%TF.GenerationSoftware,{SOFT}*%", f"%TF.CreationDate,{now}*%",
             f"%TF.ProjectId,{self.b.name},00000000-0000-0000-0000-000000000000,rev0.1*%",
             f"%TF.SameCoordinates,Original*%", f"%TF.FileFunction,{self.function}*%",
             f"%TF.FilePolarity,{self.polarity}*%", "%FSLAX46Y46*%", "%MOMM*%", "%LPD*%", "G01*"]
        for key, d in sorted(self.aps.items(), key=lambda kv: kv[1]):
            k = key[0]
            if k == "C":
                h.append(f"%ADD{d}C,{key[1]:.4f}*%")
            elif k == "R":
                h.append(f"%ADD{d}R,{key[1]:.4f}X{key[2]:.4f}*%")
            elif k == "O":
                h.append(f"%ADD{d}O,{key[1]:.4f}X{key[2]:.4f}*%")
        open(path, "w").write("\n".join(h + self.body + ["M02*"]) + "\n")


def roundrect(x, y, w, h, r, n=6):
    pts = []
    corners = ((x + w / 2 - r, y + h / 2 - r, 0), (x - w / 2 + r, y + h / 2 - r, 90),
               (x - w / 2 + r, y - h / 2 + r, 180), (x + w / 2 - r, y - h / 2 + r, 270))
    for cx, cy, a0 in corners:
        for k in range(n + 1):
            a = math.radians(a0 + 90 * k / n)
            pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
    pts.append(pts[0])
    return pts


def _area(poly):
    return 0.5 * sum(poly[i][0] * poly[i + 1][1] - poly[i + 1][0] * poly[i][1] for i in range(len(poly) - 1))


def text_polys(s, x, y, size, rot=0, mirror=False):
    """Outline polygons for a text string centred at (x, y); cap height ~ size mm. Returns [(poly, is_hole)]."""
    tp = TextPath((0, 0), s, size=size * 1.37, prop=FONT)
    bb = tp.get_extents()
    cx, cy = (bb.x0 + bb.x1) / 2, (bb.y0 + bb.y1) / 2
    polys = tp.to_polygons(closed_only=True)
    out = []
    a = math.radians(rot)
    for poly in polys:
        pts = []
        for px, py in poly:
            u, v = px - cx, py - cy
            if mirror:
                u = -u
            # text is drawn Y-up; board is Y-down
            ru, rv = u * math.cos(a) - v * math.sin(a), u * math.sin(a) + v * math.cos(a)
            pts.append((x + ru, y - rv))
        out.append(pts)
    # outer contours first (largest area), holes have opposite orientation to their outer contour
    res = []
    if not out:
        return res
    signs = [_area(p + [p[0]]) for p in out]
    outer_sign = max(signs, key=abs) > 0
    darks = [p for p, A in zip(out, signs) if (A > 0) == outer_sign]
    holes = [p for p, A in zip(out, signs) if (A > 0) != outer_sign]
    # draw each glyph outer then its holes, so a hole never clears a neighbouring glyph
    for d in darks:
        res.append((d, False))
        bx = (min(p[0] for p in d), min(p[1] for p in d), max(p[0] for p in d), max(p[1] for p in d))
        for hpoly in holes:
            hx, hy = hpoly[0]
            if bx[0] <= hx <= bx[2] and bx[1] <= hy <= bx[3]:
                res.append((hpoly, True))
    return res


def text_size(s, size):
    tp = TextPath((0, 0), s, size=size * 1.37, prop=FONT)
    bb = tp.get_extents()
    return bb.x1 - bb.x0, bb.y1 - bb.y0


# ----------------------------------------------------------------------------- silkscreen label placement
def place_labels(b, size=0.9, extra=()):
    """Find a free spot for every reference designator. Returns list of (ref, x, y, rot) and a list of skipped refs."""
    obst = []
    for c in b.comps:
        for p in c.abs_pads():
            obst.append(geom.bbox(geom.pad_shape(p, 0.2)))
        for (hx, hy, d) in c.holes():
            obst.append((hx - d / 2 - 0.2, hy - d / 2 - 0.2, hx + d / 2 + 0.2, hy + d / 2 + 0.2))
    court = {c.ref: c.courtyard() for c in b.comps}
    for e in extra:
        obst.append(e)
    placed, skipped, boxes = [], [], []

    def free(bb, own):
        if bb[0] < 0.6 or bb[1] < 0.6 or bb[2] > b.w - 0.6 or bb[3] > b.h - 0.6:
            return False
        for k in b.all_keepouts(full_only=True):
            if bb[0] < k[2] and k[0] < bb[2] and bb[1] < k[3] and k[1] < bb[3]:
                return False
        for o in obst + boxes:
            if bb[0] < o[2] and o[0] < bb[2] and bb[1] < o[3] and o[1] < bb[3]:
                return False
        for r, cb in court.items():
            if r == own:
                continue
            if bb[0] < cb[2] - 0.05 and cb[0] + 0.05 < bb[2] and bb[1] < cb[3] - 0.05 and cb[1] + 0.05 < bb[3]:
                return False
        return True

    order = sorted(b.comps, key=lambda c: (c.courtyard()[2] - c.courtyard()[0]) * (c.courtyard()[3] - c.courtyard()[1]))
    for c in order:
        if c.ref.startswith("H"):
            continue
        tw, th = text_size(c.ref, size)
        x1, y1, x2, y2 = court[c.ref]
        mx, my = (x1 + x2) / 2, (y1 + y2) / 2
        cands = []
        big = (x2 - x1) > 6 and (y2 - y1) > 4
        if big:
            cands.append((mx, my, 0))
        g = 0.15
        for dy in (0, 0.8, -0.8, 1.6, -1.6):
            cands += [(mx + dy, y1 - th / 2 - g, 0), (mx + dy, y2 + th / 2 + g, 0)]
        for dx in (0, 0.8, -0.8):
            cands += [(x2 + tw / 2 + g, my + dx, 0), (x1 - tw / 2 - g, my + dx, 0),
                      (x2 + th / 2 + g, my + dx, 90), (x1 - th / 2 - g, my + dx, 90)]
        ok = False
        for (x, y, rot) in cands:
            w_, h_ = (tw, th) if rot == 0 else (th, tw)
            bb = (x - w_ / 2, y - h_ / 2, x + w_ / 2, y + h_ / 2)
            if free(bb, c.ref):
                placed.append((c.ref, x, y, rot))
                boxes.append(bb)
                ok = True
                break
        if not ok:
            skipped.append(c.ref)
    return placed, skipped


# ----------------------------------------------------------------------------- layer builders
def copper_layer(b, layer, idx, n):
    pos = "Top" if layer == "F.Cu" else ("Bot" if layer == "B.Cu" else "Inr")
    g = Gerber(b, f"Copper,L{idx},{pos}")
    if layer in b.planes:
        plane_layer(b, g, layer)
        return g
    for c in b.comps:
        for p in c.abs_pads():
            if layer in p["layers"]:
                g.pad(p)
    for t in b.tracks:
        if t[5] == layer:
            g.line(t[4], [(t[0], t[1]), (t[2], t[3])])
    for v in b.vias:
        g.flash(g.ap("C", v[2]), v[0], v[1])
    return g


def plane_layer(b, g, layer, edge=0.5, anti=0.25, thermal_gap=0.3, spoke=0.4):
    net = b.planes[layer]
    w, h = b.w, b.h
    g.region([(edge, edge), (w - edge, edge), (w - edge, h - edge), (edge, h - edge), (edge, edge)])

    def clears():
        g.polarity_("C")
        for k in b.all_keepouts(full_only=True):
            x1, y1, x2, y2 = k
            g.region([(x1 - 0.3, y1 - 0.3), (x2 + 1, y1 - 0.3), (x2 + 1, y2 + 0.3), (x1 - 0.3, y2 + 0.3), (x1 - 0.3, y1 - 0.3)])
        for (x, y, d) in b.all_holes():
            g.flash(g.ap("C", d + 1.0), x, y)
        for v in b.vias:
            if v[4] != net:
                g.flash(g.ap("C", v[2] + 2 * anti), v[0], v[1])
        for c in b.comps:
            for p in c.abs_pads():
                if p["kind"] == "thru_hole" and p["net"] != net:
                    g.pad(dict(p, shape="rect" if p["shape"] == "roundrect" else p["shape"]), grow=anti + 0.05)

    clears()
    thermals = [p for c in b.comps for p in c.abs_pads() if p["kind"] == "thru_hole" and p["net"] == net]
    if thermals:
        g.polarity_("C")
        for p in thermals:
            g.pad(dict(p, shape="rect" if p["shape"] == "roundrect" else p["shape"]), grow=thermal_gap)
        g.polarity_("D")
        for p in thermals:
            g.pad(p)
            ex, ey = p["w"] / 2 + thermal_gap + 0.1, p["h"] / 2 + thermal_gap + 0.1
            g.line(spoke, [(p["x"] - ex, p["y"]), (p["x"] + ex, p["y"])])
            g.line(spoke, [(p["x"], p["y"] - ey), (p["x"], p["y"] + ey)])
        clears()          # spokes must never bridge into another net's clearance
    g.polarity_("D")


def mask_layer(b, side, grow=0.05):
    g = Gerber(b, f"Soldermask,{'Top' if side == 'F' else 'Bot'}", "Negative")
    cu = f"{side}.Cu"
    for c in b.comps:
        for p in c.abs_pads():
            if cu in p["layers"] and p["mask"]:
                g.pad(p, grow)
        for (x, y, d) in c.holes():
            g.flash(g.ap("C", d + 0.1), x, y)
    return g


def paste_layer(b, side):
    g = Gerber(b, f"Paste,{'Top' if side == 'F' else 'Bot'}")
    cu = f"{side}.Cu"
    for c in b.comps:
        if c.dnp:
            continue                      # no paste on not-fitted parts
        for p in c.abs_pads():
            if cu in p["layers"] and p["paste"]:
                g.pad(p)
        if side == "F":
            for p in c.paste_only():
                g.pad(p)
    return g


def silk_layer(b, side, labels):
    g = Gerber(b, f"Legend,{'Top' if side == 'F' else 'Bot'}")
    layer = f"{side}.SilkS"
    if side == "F":
        for c in b.comps:
            for pts, wd, filled in c.graphics(".SilkS"):
                if filled:
                    g.region(pts)
                else:
                    g.line(max(wd, 0.15), pts)
        for ref, x, y, rot in labels:
            g.text(x, y, ref, 0.9, rot)
    for (x, y, s, size, l) in b.texts:
        if l == layer:
            g.text(x, y, s, size, 0, mirror=(side == "B"))
    # never print on pads or holes
    g.polarity_("C")
    cu = f"{side}.Cu"
    for c in b.comps:
        for p in c.abs_pads():
            if cu in p["layers"]:
                g.pad(p, 0.1)
        for (x, y, d) in c.holes():
            g.flash(g.ap("C", d + 0.3), x, y)
    g.polarity_("D")
    return g


def edge_layer(b, r=1.0):
    g = Gerber(b, "Profile,NP")
    w, h = b.w, b.h
    d = g.ap("C", 0.1)
    g.use(d)
    B = g.body
    B.append("G75*")
    # Gerber coordinates (y up) handled by g.c; walk the outline counter-clockwise on the board as printed
    seq = [("L", r, 0, None), ("L", w - r, 0, None), ("A", w, r, (w - r, r)), ("L", w, h - r, None),
           ("A", w - r, h, (w - r, h - r)), ("L", r, h, None), ("A", 0, h - r, (r, h - r)), ("L", 0, r, None),
           ("A", r, 0, (r, r))]
    B.append(g.c(r, 0) + "D02*")
    prevpt = (r, 0)
    for kind, x, y, cen in seq[1:]:
        if kind == "L":
            B.append("G01*")
            B.append(g.c(x, y) + "D01*")
        else:
            # walking top edge left->right then down the right side is clockwise in Gerber (Y up)
            B.append("G02*")
            px, py = prevpt
            ix, iy = cen[0] - px, -(cen[1] - py)
            B.append(g.c(x, y) + f"I{int(round(ix * 1e6))}J{int(round(iy * 1e6))}D01*")
        prevpt = (x, y)
    B.append("G01*")
    return g


def drill_file(b, path, plated):
    tools = {}
    if plated:
        for v in b.vias:
            tools.setdefault(round(v[3], 3), []).append((v[0], v[1], None))
        for c in b.comps:
            for p in c.abs_pads():
                if p["drill"]:
                    if isinstance(p["drill"], tuple):
                        dw, dh = p["drill"]
                        tools.setdefault(round(min(dw, dh), 3), []).append((p["x"], p["y"], (dw, dh)))
                    else:
                        tools.setdefault(round(p["drill"], 3), []).append((p["x"], p["y"], None))
    else:
        for (x, y, d) in b.all_holes():
            tools.setdefault(round(d, 3), []).append((x, y, None))
    L = ["M48", f"; DRILL file {SOFT} {b.name} Rev 0.1", f"; FORMAT={{-:-/ absolute / metric / decimal}}",
         f"; #@! TF.FileFunction,{'Plated' if plated else 'NonPlated'},1,4,{'PTH' if plated else 'NPTH'}",
         "FMAT,2", "METRIC"]
    for i, d in enumerate(sorted(tools), 1):
        L.append(f"T{i}C{d:.3f}")
    L += ["%", "G05"]
    for i, d in enumerate(sorted(tools), 1):
        L.append(f"T{i}")
        for (x, y, slot) in tools[d]:
            if slot and abs(slot[0] - slot[1]) > 1e-6:
                dw, dh = slot
                if dh > dw:
                    a, bb = (x, y - (dh - dw) / 2), (x, y + (dh - dw) / 2)
                else:
                    a, bb = (x - (dw - dh) / 2, y), (x + (dw - dh) / 2, y)
                L.append(f"X{a[0]:.3f}Y{b.h - a[1]:.3f}G85X{bb[0]:.3f}Y{b.h - bb[1]:.3f}")
            else:
                L.append(f"X{x:.3f}Y{b.h - y:.3f}")
    L.append("M30")
    open(path, "w").write("\n".join(L) + "\n")
    return {d: len(v) for d, v in tools.items()}


def write_all(b, outdir):
    os.makedirs(outdir, exist_ok=True)
    n = b.name
    files = {}
    ext = {"F.Cu": "F_Cu.gtl", "In1.Cu": "In1_Cu.g2", "In2.Cu": "In2_Cu.g3", "B.Cu": "B_Cu.gbl"}
    for i, l in enumerate(LAYERS, 1):
        p = os.path.join(outdir, f"{n}-{ext[l]}")
        copper_layer(b, l, i, len(LAYERS)).write(p)
        files[l] = p
    for side, e in (("F", "gts"), ("B", "gbs")):
        p = os.path.join(outdir, f"{n}-{side}_Mask.{e}")
        mask_layer(b, side).write(p)
    p = os.path.join(outdir, f"{n}-F_Paste.gtp")
    paste_layer(b, "F").write(p)
    labels, skipped = place_labels(b)
    silk_layer(b, "F", labels).write(os.path.join(outdir, f"{n}-F_Silkscreen.gto"))
    silk_layer(b, "B", []).write(os.path.join(outdir, f"{n}-B_Silkscreen.gbo"))
    edge_layer(b).write(os.path.join(outdir, f"{n}-Edge_Cuts.gm1"))
    pth = drill_file(b, os.path.join(outdir, f"{n}-PTH.drl"), True)
    npth = drill_file(b, os.path.join(outdir, f"{n}-NPTH.drl"), False)
    return dict(labels=labels, skipped=skipped, pth=pth, npth=npth)
