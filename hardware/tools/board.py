"""Board model: components, nets, placement, copper geometry, Specctra DSN export and SES import."""
import math
import os
import re
import subprocess

from fp import load, rot_pt, parse, find, find_all
import geom

LAYERS = ["F.Cu", "In1.Cu", "In2.Cu", "B.Cu"]
SIGNAL_LAYERS = ["F.Cu", "B.Cu"]
FREEROUTING = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "freerouting.jar")


class Comp:
    def __init__(self, ref, fpname, value, mpn="", x=0.0, y=0.0, rot=0.0, dnp=False, note=""):
        self.ref, self.fpname, self.value, self.mpn = ref, fpname, value, mpn
        self.x, self.y, self.rot, self.dnp, self.note = x, y, rot, dnp, note
        self.fp = load(fpname)
        self.pins = {}                 # pad name -> net

    def abs_pads(self):
        """Copper pads in board coordinates: list of dicts."""
        out = []
        seen = {}
        for p in self.fp.pads:
            if p.kind == "np_thru_hole":
                continue
            cu = p.copper_layers()
            if not cu:
                continue
            dx, dy = rot_pt(p.x, p.y, self.rot)
            r = (self.rot + p.rot) % 360
            w, h = (p.w, p.h) if round(r) % 180 == 0 else (p.h, p.w)
            if round(r) % 90 != 0:
                raise ValueError(f"{self.ref}: non-orthogonal pad rotation {r}")
            name = p.name
            k = seen.get(name, 0)
            seen[name] = k + 1
            uid = name if k == 0 else f"{name}@{k}"
            shape = p.shape if p.shape != "custom" else "rect"
            if p.kind == "connect":
                kind = "smd"
            else:
                kind = p.kind
            drill = p.drill
            if isinstance(drill, tuple) and round(r) % 180 != 0:
                drill = (drill[1], drill[0])
            net = self.pins.get(name) if name else None
            out.append(dict(ref=self.ref, name=name, uid=uid, x=self.x + dx, y=self.y + dy, w=w, h=h,
                            shape=shape, kind=kind, layers=cu, drill=drill, net=net, rratio=p.rratio,
                            mask=any("Mask" in l for l in p.layers),
                            paste=any(l in ("F.Paste", "*.Paste") for l in p.layers) and kind == "smd"))
        return out

    def paste_only(self):
        """Paste apertures without copper (segmented exposed-pad paste): list of pad dicts."""
        out = []
        for p in self.fp.pads:
            if p.kind == "smd" and not p.copper_layers() and any("Paste" in l for l in p.layers):
                dx, dy = rot_pt(p.x, p.y, self.rot)
                r = (self.rot + p.rot) % 360
                w, h = (p.w, p.h) if round(r) % 180 == 0 else (p.h, p.w)
                out.append(dict(x=self.x + dx, y=self.y + dy, w=w, h=h, shape=p.shape, rratio=p.rratio))
        return out

    def holes(self):
        """Non-plated holes: (x, y, diameter)."""
        out = []
        for p in self.fp.pads:
            if p.kind == "np_thru_hole":
                dx, dy = rot_pt(p.x, p.y, self.rot)
                d = p.drill if not isinstance(p.drill, tuple) else min(p.drill)
                out.append((self.x + dx, self.y + dy, d))
        return out

    def courtyard(self):
        x1, y1, x2, y2 = self.fp.courtyard_bbox()
        pts = [rot_pt(x, y, self.rot) for x, y in ((x1, y1), (x2, y1), (x2, y2), (x1, y2))]
        xs = [self.x + p[0] for p in pts]
        ys = [self.y + p[1] for p in pts]
        return min(xs), min(ys), max(xs), max(ys)

    def keepouts(self):
        out = []
        for poly in self.fp.keepouts:
            out.append([(self.x + rot_pt(x, y, self.rot)[0], self.y + rot_pt(x, y, self.rot)[1]) for x, y in poly])
        return out

    def graphics(self, layer_suffix):
        out = []
        for g in self.fp.graphics:
            if g.layer.endswith(layer_suffix):
                pts = [(self.x + rot_pt(x, y, self.rot)[0], self.y + rot_pt(x, y, self.rot)[1]) for x, y in g.pts]
                out.append((pts, g.width, g.filled))
        return out


class Board:
    def __init__(self, name, width, height, title=""):
        self.name, self.w, self.h, self.title = name, width, height, title
        self.comps = []
        self.planes = {}          # layer -> net
        self.netclass = {}        # net -> track width (mm)
        self.default_width = 0.2
        self.clearance = 0.2
        self.via = (0.6, 0.3)
        self.tracks = []          # (x1, y1, x2, y2, width, layer, net)
        self.vias = []            # (x, y, dia, drill, net)
        self.keepout_rects = []   # (x1, y1, x2, y2, layers or None)
        self.texts = []           # (x, y, text, size, layer)
        self.fixed_tracks = []    # fan-out stubs written as protected wiring
        self.fixed_vias = []
        self.edge_clear = 0.4     # copper to board edge
        self.stub_width = 0.3

    def add(self, ref, fpname, value, mpn="", at=(0, 0), rot=0, pins=None, dnp=False, note=""):
        c = Comp(ref, fpname, value, mpn, at[0], at[1], rot, dnp, note)
        c.pins = dict(pins or {})
        pad_names = {p.name for p in c.fp.pads if p.name}
        for k in c.pins:
            if k not in pad_names:
                raise KeyError(f"{ref}: footprint {fpname} has no pad {k} (has {sorted(pad_names)})")
        self.comps.append(c)
        return c

    def comp(self, ref):
        return next(c for c in self.comps if c.ref == ref)

    def all_pads(self):
        return [p for c in self.comps for p in c.abs_pads()]

    def nets(self):
        n = {}
        for p in self.all_pads():
            if p["net"]:
                n.setdefault(p["net"], []).append(p)
        return n

    def all_holes(self):
        return [h for c in self.comps for h in c.holes()]

    def all_keepouts(self, full_only=False):
        """Rectangles where no copper is allowed on any layer (module antenna areas etc.)."""
        out = []
        for c in self.comps:
            for poly in c.keepouts():
                xs, ys = [p[0] for p in poly], [p[1] for p in poly]
                out.append((max(min(xs), 0), max(min(ys), 0), min(max(xs), self.w), min(max(ys), self.h)))
        for k in self.keepout_rects:
            if not full_only or not k[4]:
                out.append(k[:4])
        return out

    # ------------------------------------------------------------ placement checks
    def check_placement(self):
        problems = []
        cy = [(c, c.courtyard()) for c in self.comps]
        for i in range(len(cy)):
            ci, (ax1, ay1, ax2, ay2) = cy[i]
            if ax1 < -0.01 or ay1 < -0.01 or ax2 > self.w + 0.01 or ay2 > self.h + 0.01:
                if not ci.ref.startswith(("U1", "J1")):
                    problems.append(f"{ci.ref} courtyard outside board: {ax1:.2f},{ay1:.2f},{ax2:.2f},{ay2:.2f}")
            for j in range(i + 1, len(cy)):
                cj, (bx1, by1, bx2, by2) = cy[j]
                if ax1 < bx2 and bx1 < ax2 and ay1 < by2 and by1 < ay2:
                    ox = min(ax2, bx2) - max(ax1, bx1)
                    oy = min(ay2, by2) - max(ay1, by1)
                    problems.append(f"{ci.ref} overlaps {cj.ref} by {ox:.2f} x {oy:.2f} mm")
        return problems

    # ------------------------------------------------------------ Specctra DSN
    def _u(self, v):
        return int(round(v * 1000))

    def write_dsn(self, path):
        U = self._u
        L = []
        L.append(f'(pcb "{self.name}"')
        L.append('  (parser (string_quote ") (space_in_quoted_tokens on) (host_cad "CareConnect ccpcb") (host_version "0.2"))')
        L.append("  (resolution um 10)")
        L.append("  (unit um)")
        L.append("  (structure")
        for i, l in enumerate(LAYERS):
            t = "power" if l in self.planes else "signal"
            L.append(f"    (layer {l} (type {t}) (property (index {i})))")
        w, h = U(self.w), U(self.h)
        L.append(f"    (boundary (path pcb 0  0 0  {w} 0  {w} {-h}  0 {-h}  0 0))")
        for l, net in self.planes.items():
            L.append(f'    (plane "{net}" (polygon {l} 0  0 0  {w} 0  {w} {-h}  0 {-h}))')
        for (x1, y1, x2, y2) in self.all_keepouts(full_only=True):
            L.append(f"    (keepout (rect signal {U(x1)} {-U(y2)} {U(x2)} {-U(y1)}))")
            L.append(f"    (via_keepout (rect signal {U(x1)} {-U(y2)} {U(x2)} {-U(y1)}))")
        for k in self.keepout_rects:
            if k[4]:
                for l in k[4]:
                    L.append(f"    (keepout (rect {l} {U(k[0])} {-U(k[3])} {U(k[2])} {-U(k[1])}))")
        e = round(self.edge_clear - self.clearance + 0.02, 3)
        for (x1, y1, x2, y2) in ((0, 0, self.w, e), (0, self.h - e, self.w, self.h), (0, 0, e, self.h), (self.w - e, 0, self.w, self.h)):
            L.append(f"    (keepout (rect signal {U(x1)} {-U(y2)} {U(x2)} {-U(y1)}))")
        for (x, y, d) in self.all_holes():
            L.append(f"    (keepout (circle signal {U(d + 0.5)} {U(x)} {-U(y)}))")
        vd, vdr = self.via
        L.append(f'    (via "Via[0-3]_{U(vd)}:{U(vdr)}_um")')
        cl = U(self.clearance)
        L.append(f"    (rule (width {U(self.default_width)}) (clearance {cl}) (clearance {cl} (type default_smd)) (clearance {U(0.15)} (type smd_smd)))")
        L.append("  )")
        L.append("  (placement")
        for c in self.comps:
            L.append(f'    (component "IMG_{c.ref}" (place "{c.ref}" {U(c.x)} {-U(c.y)} front 0))')
        L.append("  )")
        L.append("  (library")
        stacks = {}
        for c in self.comps:
            pins = []
            for p in c.abs_pads():
                ps = self._padstack(p)
                stacks[ps[0]] = ps[1]
                pins.append(f'      (pin "{ps[0]}" "{p["uid"]}" {U(p["x"] - c.x)} {-U(p["y"] - c.y)})')
            L.append(f'    (image "IMG_{c.ref}"')
            L += pins
            L.append("    )")
        for name, body in stacks.items():
            L.append(f'    (padstack "{name}"')
            L += body
            L.append("      (attach off)")
            L.append("    )")
        L.append(f'    (padstack "Via[0-3]_{U(vd)}:{U(vdr)}_um"')
        for l in LAYERS:
            L.append(f"      (shape (circle {l} {U(vd)}))")
        L.append("      (attach off)")
        L.append("    )")
        L.append("  )")
        L.append("  (network")
        nets = self.nets()
        for net, pads in nets.items():
            ids = " ".join(f'{p["ref"]}-{p["uid"]}' for p in pads)
            L.append(f'    (net "{net}" (pins {ids}))')
        default = [n for n in nets if n not in self.netclass]
        L.append('    (class "default" ' + " ".join(f'"{n}"' for n in default) +
                 f' (circuit (use_via "Via[0-3]_{U(vd)}:{U(vdr)}_um")) (rule (width {U(self.default_width)}) (clearance {cl})))')
        by_w = {}
        for n, wd in self.netclass.items():
            if n in nets:
                by_w.setdefault(wd, []).append(n)
        for wd, ns in by_w.items():
            L.append(f'    (class "w{U(wd)}" ' + " ".join(f'"{n}"' for n in ns) +
                     f' (circuit (use_via "Via[0-3]_{U(vd)}:{U(vdr)}_um")) (rule (width {U(wd)}) (clearance {cl})))')
        L.append("  )")
        L.append("  (wiring")
        for (x1, y1, x2, y2, wd, l, net) in self.fixed_tracks:
            L.append(f'    (wire (path {l} {U(wd)} {U(x1)} {-U(y1)} {U(x2)} {-U(y2)}) (net "{net}") (type protect))')
        for (x, y, d, dr, net) in self.fixed_vias:
            L.append(f'    (via "Via[0-3]_{U(vd)}:{U(vdr)}_um" {U(x)} {-U(y)} (net "{net}") (type protect))')
        L.append("  )")
        L.append(")")
        open(path, "w").write("\n".join(L) + "\n")

    def _padstack(self, p):
        U = self._u
        w, h = p["w"], p["h"]
        layers = p["layers"] if p["kind"] == "smd" else LAYERS
        key = f'{p["shape"]}_{U(w)}x{U(h)}_{"T" if p["kind"] != "smd" else "S"}{"".join(l[0] for l in layers)}'
        body = []
        for l in layers:
            if p["shape"] == "circle":
                body.append(f"      (shape (circle {l} {U(w)}))")
            elif p["shape"] == "oval":
                if w >= h:
                    r = (w - h) / 2
                    body.append(f"      (shape (path {l} {U(h)} {-U(r)} 0 {U(r)} 0))")
                else:
                    r = (h - w) / 2
                    body.append(f"      (shape (path {l} {U(w)} 0 {-U(r)} 0 {U(r)}))")
            else:
                body.append(f"      (shape (rect {l} {-U(w / 2)} {-U(h / 2)} {U(w / 2)} {U(h / 2)}))")
        return key, body

    # ------------------------------------------------------------ routing
    def autoroute(self, workdir, passes=30, timeout=600):
        workdir = os.path.abspath(workdir)
        dsn = os.path.join(workdir, self.name + ".dsn")
        ses = os.path.join(workdir, self.name + ".ses")
        self.write_dsn(dsn)
        if os.path.exists(ses):
            os.remove(ses)
        cmd = ["java", "-jar", FREEROUTING, "-de", dsn, "-do", ses, "-mp", str(passes),
               "--gui.enabled=false"]
        for attempt in range(3):
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, cwd=workdir)
            log = r.stdout + r.stderr
            if os.path.exists(ses) and os.path.getsize(ses) > 100:
                break
        open(os.path.join(workdir, self.name + "_freerouting.log"), "w").write(log)
        if not os.path.exists(ses):
            raise RuntimeError("Freerouting produced no SES:\n" + log[-3000:])
        self.read_ses(ses)
        return log

    def read_ses(self, path):
        txt = open(path).read()
        root = parse(txt)[0]
        res = 10.0
        rs = find(find(root, "routes"), "resolution")
        if rs is not None:
            res = float(rs[2])
        scale = 1.0 / (1000.0 * res) if rs is not None and rs[1] == "um" else 1.0 / 1000.0
        if rs is not None and rs[1] == "mil":
            scale = 0.0254 / res
        self.tracks, self.vias = [], []
        net_out = find(find(root, "routes"), "network_out")
        vd, vdr = self.via
        for net in find_all(net_out, "net"):
            name = net[1]
            for wire in find_all(net, "wire"):
                path = find(wire, "path")
                layer, width = path[1], float(path[2]) * scale
                coords = [float(v) * scale for v in path[3:] if not isinstance(v, list)]
                pts = [(coords[i], -coords[i + 1]) for i in range(0, len(coords) - 1, 2)]
                for a, b in zip(pts, pts[1:]):
                    self.tracks.append((a[0], a[1], b[0], b[1], width, layer, name))
            for via in find_all(net, "via"):
                x, y = float(via[2]) * scale, -float(via[3]) * scale
                self.vias.append((x, y, vd, vdr, name))
        # protected fan-out wiring may or may not be echoed in the session file: merge without duplicates
        key = lambda t: tuple(round(v, 3) for v in t[:5]) + tuple(t[5:])
        have = {key(t) for t in self.tracks} | {key((t[2], t[3], t[0], t[1]) + t[4:]) for t in self.tracks}
        self.tracks += [t for t in self.fixed_tracks if key(t) not in have]
        havev = {(round(v[0], 3), round(v[1], 3)) for v in self.vias}
        self.vias += [v for v in self.fixed_vias if (round(v[0], 3), round(v[1], 3)) not in havev]

    # ------------------------------------------------------------ copper model
    def copper(self, with_routes=True):
        """All copper objects: dict(kind, net, layers, shape, ref)."""
        out = []
        for c in self.comps:
            for p in c.abs_pads():
                out.append(dict(kind="pad", net=p["net"], layers=p["layers"], shape=geom.pad_shape(p),
                                ref=f'{c.ref}.{p["name"]}', pad=p))
        tr = self.tracks if with_routes else self.fixed_tracks
        vi = self.vias if with_routes else self.fixed_vias
        for t in tr:
            out.append(dict(kind="track", net=t[6], layers=[t[5]], shape=("s", t[0], t[1], t[2], t[3], t[4] / 2),
                            ref=f"track {t[6]}"))
        for v in vi:
            out.append(dict(kind="via", net=v[4], layers=LAYERS, shape=("c", v[0], v[1], v[2] / 2), ref=f"via {v[4]}",
                            drill=v[3]))
        return out

    # ------------------------------------------------------------ plane fan-out
    def fanout(self, skip=()):
        """Give every SMD pad on a plane net its own via (short stub, outward), deterministic and DRC-checked."""
        plane_nets = set(self.planes.values())
        cl = self.clearance
        vd, vdr = self.via
        objs = self.copper(with_routes=False)
        grid = geom.Grid(2.0)
        for o in objs:
            grid.add(o, o["shape"])
        keep = self.all_keepouts()
        holes = self.all_holes()
        placed = []
        failed = []

        def legal(shape, net, layers, is_via):
            bb = geom.bbox(shape)
            m = self.edge_clear
            if bb[0] < m or bb[1] < m or bb[2] > self.w - m or bb[3] > self.h - m:
                return False
            for k in keep:
                if bb[0] < k[2] and k[0] < bb[2] and bb[1] < k[3] and k[1] < bb[3]:
                    return False
            for k in self.keepout_rects:
                if k[4] and any(l in k[4] for l in layers):
                    if bb[0] < k[2] and k[0] < bb[2] and bb[1] < k[3] and k[1] < bb[3]:
                        return False
            for (hx, hy, hd) in holes:
                if geom.dist(shape, ("c", hx, hy, hd / 2)) < 0.3:
                    return False
            for o in grid.near(shape, cl + 0.5):
                if not set(o["layers"]) & set(layers):
                    continue
                d = geom.dist(shape, o["shape"])
                if o["net"] != net and d < cl:
                    return False
                if is_via and o["kind"] == "via" and d < 0.25:     # drill-to-drill spacing
                    return False
            return True

        def commit(tracks, vias):
            for t in tracks:
                self.fixed_tracks.append(t)
                o = dict(kind="track", net=t[6], layers=[t[5]], shape=("s", t[0], t[1], t[2], t[3], t[4] / 2), ref="stub")
                grid.add(o, o["shape"])
            for v in vias:
                self.fixed_vias.append(v)
                o = dict(kind="via", net=v[4], layers=LAYERS, shape=("c", v[0], v[1], vd / 2), ref="via")
                grid.add(o, o["shape"])

        for c in self.comps:
            pads = [p for p in c.abs_pads() if p["net"] in plane_nets and p["kind"] == "smd"]
            if c.ref in skip:
                continue
            by_name = {}
            for p in pads:
                by_name.setdefault(p["name"], []).append(p)
            for name, group in by_name.items():
                net = group[0]["net"]
                layer = group[0]["layers"][0]
                if len(group) >= 4:
                    # exposed-pad grid: vias in the gaps between the squares, joined to the neighbouring squares
                    xs = sorted({round(p["x"], 3) for p in group})
                    ys = sorted({round(p["y"], 3) for p in group})
                    for x in [(a + b) / 2 for a, b in zip(xs, xs[1:])]:
                        for y in [(a + b) / 2 for a, b in zip(ys, ys[1:])]:
                            v = (x, y, vd, vdr, net)
                            sts = []
                            for p in group:
                                if abs(abs(p["x"] - x) - (xs[1] - xs[0]) / 2) < 0.01 and abs(abs(p["y"] - y) - (ys[1] - ys[0]) / 2) < 0.01:
                                    sts.append((x, y, p["x"], p["y"], self.stub_width, layer, net))
                            uniq = list({(round(t[2], 3), round(t[3], 3)): t for t in sts}.values())
                            commit(uniq, [v])
                    continue
                big = [p for p in group if p["w"] * p["h"] >= 3.0 and p["shape"] == "rect"]
                if big:
                    p = big[0]
                    nx = max(1, int((p["w"] - 0.9) // 1.0) + 1)
                    ny = max(1, int((p["h"] - 0.9) // 1.0) + 1)
                    vs = []
                    for i in range(nx):
                        for j in range(ny):
                            x = p["x"] - (nx - 1) * 0.5 + i * 1.0
                            y = p["y"] - (ny - 1) * 0.5 + j * 1.0
                            vs.append((x, y, vd, vdr, net))
                    commit([], vs)
                    continue
                for p in group:
                    if p["name"] and len(group) > 1 and p is not group[0]:
                        continue
                    ok = self._fanout_pad(c, p, net, layer, legal, commit)
                    if not ok:
                        failed.append(f'{c.ref}.{p["name"]}')
        return failed

    def _fanout_pad(self, c, p, net, layer, legal, commit):
        vd, vdr = self.via
        cx, cy = c.x, c.y
        if c.ref.startswith("U") or len(c.abs_pads()) > 3:
            cx, cy = (lambda b: ((b[0] + b[2]) / 2, (b[1] + b[3]) / 2))(c.courtyard())
        ox, oy = p["x"] - cx, p["y"] - cy
        base = math.atan2(oy, ox) if abs(ox) + abs(oy) > 1e-6 else 0.0
        dirs = sorted(range(16), key=lambda k: abs(((k * math.pi / 8 - base + math.pi) % (2 * math.pi)) - math.pi))
        for d in [0.0, 0.15, 0.3, 0.5, 0.75, 1.0, 1.3, 1.7, 2.2]:
            for k in dirs:
                a = k * math.pi / 8
                ux, uy = math.cos(a), math.sin(a)
                # distance from pad centre to pad edge along this direction
                e = min(p["w"] / 2 / abs(ux) if abs(ux) > 1e-9 else 1e9, p["h"] / 2 / abs(uy) if abs(uy) > 1e-9 else 1e9)
                if p["shape"] == "circle":
                    e = p["w"] / 2
                r = e + vd / 2 + 0.1 + d
                x, y = p["x"] + ux * r, p["y"] + uy * r
                vs = ("c", x, y, vd / 2)
                if not legal(vs, net, LAYERS, True):
                    continue
                st = ("s", p["x"], p["y"], x, y, self.stub_width / 2)
                if not legal(st, net, [layer], False):
                    continue
                commit([(p["x"], p["y"], x, y, self.stub_width, layer, net)], [(x, y, vd, vdr, net)])
                return True
        return False
