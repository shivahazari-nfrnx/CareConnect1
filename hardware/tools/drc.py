"""Design-rule and connectivity check on the routed board (independent of the router)."""
import geom
from board import LAYERS


class UF:
    def __init__(self):
        self.p = {}

    def f(self, a):
        self.p.setdefault(a, a)
        while self.p[a] != a:
            self.p[a] = self.p[self.p[a]]
            a = self.p[a]
        return a

    def u(self, a, b):
        self.p[self.f(a)] = self.f(b)


def run(b, smd_smd=0.15, hole_cl=0.25, min_width=0.2, min_ring=0.125):
    objs = b.copper()
    cl = b.clearance
    grid = geom.Grid(2.0)
    for i, o in enumerate(objs):
        o["i"] = i
        grid.add(o, o["shape"])
    errors, warnings = [], []
    uf = UF()
    plane_of = {net: l for l, net in b.planes.items()}

    # ---- clearance and same-net contact
    worst = 99.0
    for o in objs:
        for q in grid.near(o["shape"], cl + 0.1):
            if q["i"] <= o["i"]:
                continue
            if not set(o["layers"]) & set(q["layers"]):
                continue
            d = geom.dist(o["shape"], q["shape"])
            same = o["net"] is not None and o["net"] == q["net"]
            if same:
                if d < 1e-3:
                    uf.u(o["i"], q["i"])
                continue
            need = cl
            if o["kind"] == "pad" and q["kind"] == "pad":
                need = smd_smd
                if o["ref"].split(".")[0] == q["ref"].split(".")[0]:
                    need = 0.1        # spacing fixed by the manufacturer's land pattern
            if d < need - 1e-4:
                errors.append(f"clearance {d:.3f} mm < {need} : {o['ref']} [{o['net']}] / {q['ref']} [{q['net']}] "
                              f"on {sorted(set(o['layers']) & set(q['layers']))} near ({geom.bbox(o['shape'])[0]:.2f}, {geom.bbox(o['shape'])[1]:.2f})")
            if o["kind"] != "pad" or q["kind"] != "pad":
                worst = min(worst, d)

    # ---- planes join vias and through-hole pads of their net
    for o in objs:
        if o["net"] in plane_of and (o["kind"] == "via" or (o["kind"] == "pad" and o["pad"]["kind"] == "thru_hole")):
            uf.u(o["i"], "plane:" + o["net"])

    # ---- connectivity
    nets = {}
    for o in objs:
        if o["kind"] == "pad" and o["net"]:
            nets.setdefault(o["net"], []).append(o)
    unrouted = {}
    for net, pads in nets.items():
        groups = {}
        for p in pads:
            groups.setdefault(uf.f(p["i"]), []).append(p["ref"])
        if len(groups) > 1:
            unrouted[net] = sorted(groups.values(), key=len)
    for net, gs in unrouted.items():
        errors.append(f"unconnected net {net}: {len(gs)} islands, smallest {gs[0][:6]}")
    # dangling copper (tracks/vias not touching anything of their net)
    for o in objs:
        if o["kind"] in ("track", "via"):
            r = uf.f(o["i"])
            if not any(uf.f(p["i"]) == r for p in nets.get(o["net"], [])) and r != uf.f("plane:" + str(o["net"])):
                warnings.append(f"dangling {o['kind']} on {o['net']} at {geom.bbox(o['shape'])[:2]}")

    # ---- board edge, keepouts, holes
    m = b.edge_clear
    for o in objs:
        bb = geom.bbox(o["shape"])
        if bb[0] < m - 1e-3 or bb[1] < m - 1e-3 or bb[2] > b.w - m + 1e-3 or bb[3] > b.h - m + 1e-3:
            if o["kind"] == "pad" and o["ref"].startswith("U1."):
                continue
            errors.append(f"edge clearance: {o['ref']} [{o['net']}] bbox {tuple(round(v, 2) for v in bb)}")
        for k in b.all_keepouts(full_only=True):
            if bb[0] < k[2] - 1e-3 and k[0] < bb[2] - 1e-3 and bb[1] < k[3] - 1e-3 and k[1] < bb[3] - 1e-3:
                if o["kind"] == "pad":
                    continue
                errors.append(f"copper in antenna keep-out: {o['ref']} [{o['net']}]")
        for k in b.keepout_rects:
            if k[4] and set(k[4]) & set(o["layers"]) and o["kind"] != "pad":
                if bb[0] < k[2] - 1e-3 and k[0] < bb[2] - 1e-3 and bb[1] < k[3] - 1e-3 and k[1] < bb[3] - 1e-3:
                    if geom.dist(o["shape"], ("r",) + tuple(k[:4])) < 1e-6:
                        errors.append(f"copper under module body: {o['ref']} [{o['net']}] at {tuple(round(v, 2) for v in bb[:2])}")
        for (hx, hy, hd) in b.all_holes():
            if geom.dist(o["shape"], ("c", hx, hy, hd / 2)) < hole_cl:
                errors.append(f"copper {o['ref']} [{o['net']}] too close to NPTH at ({hx:.2f}, {hy:.2f})")

    # ---- drill spacing, widths, rings
    drills = [(v[0], v[1], v[3]) for v in b.vias]
    for c in b.comps:
        for p in c.abs_pads():
            if p["drill"]:
                d = p["drill"] if not isinstance(p["drill"], tuple) else min(p["drill"])
                drills.append((p["x"], p["y"], d))
    drills += b.all_holes()
    for i in range(len(drills)):
        for j in range(i + 1, len(drills)):
            a, c2 = drills[i], drills[j]
            gap = ((a[0] - c2[0]) ** 2 + (a[1] - c2[1]) ** 2) ** 0.5 - a[2] / 2 - c2[2] / 2
            if gap < 0.25 and gap > -1e-6 and not (abs(a[0] - c2[0]) < 1e-6 and abs(a[1] - c2[1]) < 1e-6):
                errors.append(f"drill-to-drill {gap:.3f} mm at ({a[0]:.2f}, {a[1]:.2f})")
    for t in b.tracks:
        if t[4] < min_width - 1e-4:
            errors.append(f"track width {t[4]:.3f} on {t[6]}")
    for v in b.vias:
        if (v[2] - v[3]) / 2 < min_ring - 1e-4:
            errors.append(f"via ring {(v[2] - v[3]) / 2:.3f} on {v[4]}")
    stats = dict(tracks=len(b.tracks), vias=len(b.vias), nets=len(nets), unrouted=len(unrouted),
                 min_track_clearance=round(worst, 3),
                 length_mm=round(sum(((t[2] - t[0]) ** 2 + (t[3] - t[1]) ** 2) ** 0.5 for t in b.tracks), 1))
    return errors, warnings, stats
