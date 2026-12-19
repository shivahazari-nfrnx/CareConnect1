"""Small 2-D geometry kernel for copper clearance checks.

Shapes:
  ('c', x, y, r)               circle
  ('s', x1, y1, x2, y2, r)     capsule (track segment, oval pad)
  ('r', x1, y1, x2, y2)        axis-aligned rectangle (rect and roundrect pads, conservative)
"""
import math


def _seg_seg(ax, ay, bx, by, cx, cy, dx, dy):
    """Shortest distance between segments AB and CD."""
    if _seg_intersect(ax, ay, bx, by, cx, cy, dx, dy):
        return 0.0
    return min(_pt_seg(ax, ay, cx, cy, dx, dy), _pt_seg(bx, by, cx, cy, dx, dy),
               _pt_seg(cx, cy, ax, ay, bx, by), _pt_seg(dx, dy, ax, ay, bx, by))


def _pt_seg(px, py, ax, ay, bx, by):
    vx, vy = bx - ax, by - ay
    L = vx * vx + vy * vy
    if L < 1e-18:
        return math.hypot(px - ax, py - ay)
    t = max(0.0, min(1.0, ((px - ax) * vx + (py - ay) * vy) / L))
    return math.hypot(px - ax - t * vx, py - ay - t * vy)


def _orient(ax, ay, bx, by, cx, cy):
    v = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
    return 0 if abs(v) < 1e-15 else (1 if v > 0 else -1)


def _seg_intersect(ax, ay, bx, by, cx, cy, dx, dy):
    o1, o2 = _orient(ax, ay, bx, by, cx, cy), _orient(ax, ay, bx, by, dx, dy)
    o3, o4 = _orient(cx, cy, dx, dy, ax, ay), _orient(cx, cy, dx, dy, bx, by)
    if o1 != o2 and o3 != o4 and 0 not in (o1, o2, o3, o4):
        return True
    return False


def _inside_rect(x, y, r):
    return r[1] - 1e-12 <= x <= r[3] + 1e-12 and r[2] - 1e-12 <= y <= r[4] + 1e-12


def _seg_rect(x1, y1, x2, y2, r):
    if _inside_rect(x1, y1, r) or _inside_rect(x2, y2, r):
        return 0.0
    _, a, b, c, d = r
    edges = ((a, b, c, b), (c, b, c, d), (c, d, a, d), (a, d, a, b))
    return min(_seg_seg(x1, y1, x2, y2, *e) for e in edges)


def as_seg(s):
    if s[0] == "c":
        return s[1], s[2], s[1], s[2], s[3]
    return s[1], s[2], s[3], s[4], s[5]


def dist(a, b):
    """Edge-to-edge distance (0 if touching or overlapping)."""
    if a[0] == "r" and b[0] == "r":
        dx = max(b[1] - a[3], a[1] - b[3], 0.0)
        dy = max(b[2] - a[4], a[2] - b[4], 0.0)
        return math.hypot(dx, dy)
    if a[0] == "r":
        a, b = b, a
    x1, y1, x2, y2, ra = as_seg(a)
    if b[0] == "r":
        return max(0.0, _seg_rect(x1, y1, x2, y2, b) - ra)
    u1, v1, u2, v2, rb = as_seg(b)
    return max(0.0, _seg_seg(x1, y1, x2, y2, u1, v1, u2, v2) - ra - rb)


def bbox(s):
    if s[0] == "r":
        return s[1], s[2], s[3], s[4]
    x1, y1, x2, y2, r = as_seg(s)
    return min(x1, x2) - r, min(y1, y2) - r, max(x1, x2) + r, max(y1, y2) + r


def pad_shape(p, grow=0.0):
    x, y, w, h = p["x"], p["y"], p["w"] + 2 * grow, p["h"] + 2 * grow
    if p["shape"] == "circle":
        return ("c", x, y, w / 2)
    if p["shape"] == "oval":
        if w >= h:
            r = h / 2
            return ("s", x - w / 2 + r, y, x + w / 2 - r, y, r)
        r = w / 2
        return ("s", x, y - h / 2 + r, x, y + h / 2 - r, r)
    return ("r", x - w / 2, y - h / 2, x + w / 2, y + h / 2)


class Grid:
    """Uniform spatial hash for fast neighbour queries."""

    def __init__(self, cell=2.0):
        self.cell, self.d = cell, {}

    def _keys(self, bb, pad=0.0):
        c = self.cell
        for i in range(int(math.floor((bb[0] - pad) / c)), int(math.floor((bb[2] + pad) / c)) + 1):
            for j in range(int(math.floor((bb[1] - pad) / c)), int(math.floor((bb[3] + pad) / c)) + 1):
                yield (i, j)

    def add(self, item, shape):
        for k in self._keys(bbox(shape)):
            self.d.setdefault(k, []).append(item)

    def near(self, shape, pad):
        seen = set()
        for k in self._keys(bbox(shape), pad):
            for it in self.d.get(k, ()):
                if id(it) not in seen:
                    seen.add(id(it))
                    yield it
