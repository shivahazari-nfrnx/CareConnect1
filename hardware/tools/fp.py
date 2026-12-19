"""KiCad footprint loading (KiCad 5 .kicad_mod, KiCad 8 .kicad_mod, and footprints embedded in a .kicad_pcb)."""
import math
import os
import re

EDA = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LIB = os.path.join(EDA, "fp")
ESP_LIB = os.path.join(EDA, "esp", "footprints", "Espressif.pretty")
SEEED_PCB = os.path.join(EDA, "opl", "Seeed Studio Wio SX1262 for XIAO ESP32S3", "Wio-SX1262 for ESP32S3.kicad_pcb")


# ---------------------------------------------------------------- s-expressions
def tokenize(s):
    i, n = 0, len(s)
    while i < n:
        c = s[i]
        if c in " \t\r\n":
            i += 1
        elif c == "(" or c == ")":
            yield c
            i += 1
        elif c == '"':
            j = i + 1
            buf = []
            while s[j] != '"':
                if s[j] == "\\":
                    buf.append(s[j + 1])
                    j += 2
                else:
                    buf.append(s[j])
                    j += 1
            yield ("str", "".join(buf))
            i = j + 1
        else:
            j = i
            while j < n and s[j] not in " \t\r\n()":
                j += 1
            yield s[i:j]
            i = j


def parse(s):
    stack = [[]]
    for t in tokenize(s):
        if t == "(":
            stack.append([])
        elif t == ")":
            x = stack.pop()
            stack[-1].append(x)
        else:
            stack[-1].append(t[1] if isinstance(t, tuple) else t)
    return stack[0]


def find(node, key):
    for x in node:
        if isinstance(x, list) and x and x[0] == key:
            return x
    return None


def find_all(node, key):
    return [x for x in node if isinstance(x, list) and x and x[0] == key]


def num(x):
    return float(x)


# ---------------------------------------------------------------- footprint model
class Pad:
    def __init__(self, name, kind, shape, x, y, rot, w, h, layers, drill=None, rratio=0.25, poly=None):
        self.name, self.kind, self.shape = name, kind, shape   # kind: smd | thru_hole | np_thru_hole
        self.x, self.y, self.rot, self.w, self.h = x, y, rot, w, h
        self.layers, self.drill, self.rratio = layers, drill, rratio
        self.poly = poly          # custom shape outline (local), list of (x, y)

    def copper_layers(self, nlayers=4):
        cu = []
        for l in self.layers:
            if l in ("*.Cu", "*.Cu "):
                cu = ["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"]
            elif l in ("F.Cu", "B.Cu"):
                cu.append(l)
        return cu


class Graphic:
    def __init__(self, kind, layer, pts, width, filled=False):
        self.kind, self.layer, self.pts, self.width, self.filled = kind, layer, pts, width, filled


class Footprint:
    def __init__(self, name):
        self.name = name
        self.pads = []
        self.graphics = []
        self.keepouts = []    # list of polygons (local) with no copper allowed

    def courtyard_bbox(self):
        pts = [p for g in self.graphics if g.layer.endswith("CrtYd") for p in g.pts]
        if not pts:
            pts = []
            for p in self.pads:
                r = max(p.w, p.h) / 2
                pts += [(p.x - r, p.y - r), (p.x + r, p.y + r)]
        xs, ys = [p[0] for p in pts], [p[1] for p in pts]
        return min(xs), min(ys), max(xs), max(ys)


def _xy(node, key="at"):
    a = find(node, key)
    if a is None:
        return 0.0, 0.0, 0.0
    x, y = num(a[1]), num(a[2])
    r = num(a[3]) if len(a) > 3 and re.match(r"^-?[\d.]+$", str(a[3])) else 0.0
    return x, y, r


def _width(node):
    w = find(node, "width")
    if w is None:
        st = find(node, "stroke")
        if st is not None:
            w = find(st, "width")
    return num(w[1]) if w is not None else 0.12


def _layer(node):
    l = find(node, "layer")
    return l[1] if l is not None else ""


def from_sexpr(node):
    fp = Footprint(node[1])
    for item in node[2:]:
        if not isinstance(item, list) or not item:
            continue
        k = item[0]
        if k == "pad":
            name, kind, shape = item[1], item[2], item[3]
            x, y, r = _xy(item)
            sz = find(item, "size")
            w, h = num(sz[1]), num(sz[2])
            layers = find(item, "layers")[1:]
            dr = find(item, "drill")
            drill = None
            if dr is not None:
                vals = [v for v in dr[1:] if not isinstance(v, list) and v != "oval"]
                drill = num(vals[0]) if vals else None
                if "oval" in dr[1:]:
                    drill = (num(vals[0]), num(vals[1]) if len(vals) > 1 else num(vals[0]))
            rr = find(item, "roundrect_rratio")
            poly = None
            if shape == "custom":
                prims = find(item, "primitives")
                if prims is not None:
                    gp = find(prims, "gr_poly")
                    if gp is not None:
                        poly = [(num(p[1]), num(p[2])) for p in find(gp, "pts")[1:]]
            fp.pads.append(Pad(name, kind, shape, x, y, r, w, h, layers, drill,
                               num(rr[1]) if rr is not None else 0.25, poly))
        elif k in ("fp_line", "fp_rect", "fp_poly", "fp_circle", "fp_arc"):
            layer = _layer(item)
            w = _width(item)
            if k == "fp_line":
                s, e = find(item, "start"), find(item, "end")
                pts = [(num(s[1]), num(s[2])), (num(e[1]), num(e[2]))]
                fp.graphics.append(Graphic("line", layer, pts, w))
            elif k == "fp_rect":
                s, e = find(item, "start"), find(item, "end")
                x1, y1, x2, y2 = num(s[1]), num(s[2]), num(e[1]), num(e[2])
                pts = [(x1, y1), (x2, y1), (x2, y2), (x1, y2), (x1, y1)]
                fp.graphics.append(Graphic("line", layer, pts, w))
            elif k == "fp_poly":
                pts = [(num(p[1]), num(p[2])) for p in find(item, "pts")[1:] if p[0] == "xy"]
                fill = find(item, "fill")
                fp.graphics.append(Graphic("poly", layer, pts + [pts[0]], w,
                                           filled=fill is not None and fill[1] in ("solid", "yes")))
            elif k == "fp_circle":
                c, e = find(item, "center"), find(item, "end")
                cx, cy = num(c[1]), num(c[2])
                rad = math.hypot(num(e[1]) - cx, num(e[2]) - cy)
                pts = [(cx + rad * math.cos(a * math.pi / 18), cy + rad * math.sin(a * math.pi / 18)) for a in range(37)]
                fp.graphics.append(Graphic("line", layer, pts, w))
            elif k == "fp_arc":
                s, e = find(item, "start"), find(item, "end")
                m = find(item, "mid")
                if m is not None:   # KiCad 6+: start mid end
                    p1, p2, p3 = (num(s[1]), num(s[2])), (num(m[1]), num(m[2])), (num(e[1]), num(e[2]))
                    pts = _arc3(p1, p2, p3)
                else:               # KiCad 5: start = centre, end = start point, angle
                    cx, cy = num(s[1]), num(s[2])
                    sx, sy = num(e[1]), num(e[2])
                    ang = num(find(item, "angle")[1])
                    rad = math.hypot(sx - cx, sy - cy)
                    a0 = math.atan2(sy - cy, sx - cx)
                    pts = [(cx + rad * math.cos(a0 + math.radians(ang) * t / 16),
                            cy + rad * math.sin(a0 + math.radians(ang) * t / 16)) for t in range(17)]
                fp.graphics.append(Graphic("line", layer, pts, w))
        elif k == "zone":
            kp = find(item, "keepout")
            poly = find(item, "polygon")
            if kp is not None and poly is not None:
                pts = [(num(p[1]), num(p[2])) for p in find(poly, "pts")[1:]]
                fp.keepouts.append(pts)
    return fp


def _arc3(p1, p2, p3, n=16):
    (x1, y1), (x2, y2), (x3, y3) = p1, p2, p3
    d = 2 * (x1 * (y2 - y3) + x2 * (y3 - y1) + x3 * (y1 - y2))
    if abs(d) < 1e-9:
        return [p1, p3]
    ux = ((x1**2 + y1**2) * (y2 - y3) + (x2**2 + y2**2) * (y3 - y1) + (x3**2 + y3**2) * (y1 - y2)) / d
    uy = ((x1**2 + y1**2) * (x3 - x2) + (x2**2 + y2**2) * (x1 - x3) + (x3**2 + y3**2) * (x2 - x1)) / d
    r = math.hypot(x1 - ux, y1 - uy)
    a1, a2, a3 = (math.atan2(y - uy, x - ux) for x, y in (p1, p2, p3))
    def norm(a):
        return a % (2 * math.pi)
    sweep = norm(a3 - a1)
    if norm(a2 - a1) > sweep:
        sweep -= 2 * math.pi
    return [(ux + r * math.cos(a1 + sweep * t / n), uy + r * math.sin(a1 + sweep * t / n)) for t in range(n + 1)]


_cache = {}


def load(libname):
    """'Lib:Name' from the KiCad library mirror, 'Espressif:Name', or 'Seeed:MODULE12P'."""
    if libname in _cache:
        return _cache[libname]
    lib, name = libname.split(":", 1)
    if lib == "Espressif":
        node = parse(open(os.path.join(ESP_LIB, name + ".kicad_mod")).read())[0]
    elif lib == "Seeed":
        txt = open(SEEED_PCB).read()
        i = txt.find('(footprint "Module:MODULE12P-1.27-11X11.6MM"')
        depth, j = 0, i
        while True:
            if txt[j] == "(":
                depth += 1
            elif txt[j] == ")":
                depth -= 1
                if depth == 0:
                    break
            j += 1
        node = parse(txt[i:j + 1])[0]
        # footprints inside a board are stored placed: keep geometry local (pads already local, rotation in 'at')
        rot = _xy(node)[2]
        node = [x for x in node if not (isinstance(x, list) and x and x[0] == "at")]
        for p in find_all(node, "pad"):
            a = find(p, "at")
            absrot = num(a[3]) if len(a) > 3 else 0.0
            pr = (absrot - rot) % 360
            del a[3:]
            if abs(pr) > 1e-6:
                a.append(str(pr))
        for x in node:
            if isinstance(x, list) and x and x[0] in ("fp_text", "property"):
                pass
    else:
        node = parse(open(os.path.join(LIB, lib + ".pretty", name + ".kicad_mod")).read())[0]
    fp = from_sexpr(node)
    fp.name = libname
    _cache[libname] = fp
    return fp


def rot_pt(x, y, deg):
    """Rotate a local point by a KiCad angle (degrees, counter-clockwise as seen on screen, Y down)."""
    a = math.radians(deg)
    return x * math.cos(a) + y * math.sin(a), -x * math.sin(a) + y * math.cos(a)
