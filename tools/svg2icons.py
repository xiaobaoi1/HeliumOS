#!/usr/bin/env python3
"""把 SVG 图标光栅化成 HeliumOS 可用的 C 数组。

用法：python tools/svg2icons.py
输出：user/fm_icons.h（32 位 0xAARRGGBB，直通 alpha，绘制时由 fm_blit_icon 混合）

只覆盖这些图标用到的 SVG 子集：path/rect/circle/g、直线与二三次贝塞尔与圆弧、
纯色与线性渐变填充、描边（按线段宽度近似）、fill-rule、fill-opacity。
不支持滤镜、裁剪路径、mask、径向渐变。
"""

import math
import os
import re
import xml.etree.ElementTree as ET

SS = 8                       # 超采样倍数
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ICON_DIR = r"A:\DecoProj\icons"

EXTRA_SVGS = {
    # 放大镜：搜索按钮
    "search": """<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
  <path stroke="#E0DFDF" stroke-width="1.6" stroke-linecap="round" fill="none"
        d="M6.6 1.4a5.2 5.2 0 1 0 0 10.4 5.2 5.2 0 0 0 0-10.4Z"/>
  <path stroke="#E0DFDF" stroke-width="1.9" stroke-linecap="round"
        d="M10.6 10.6L14.6 14.6"/>
</svg>""",
    # 开始按钮：Win11 四格徽标
    "start": """<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 18 18">
  <rect x="0.5" y="0.5" width="7.6" height="7.6" rx="1.2" fill="#4CC2FF"/>
  <rect x="9.9" y="0.5" width="7.6" height="7.6" rx="1.2" fill="#4CC2FF"/>
  <rect x="0.5" y="9.9" width="7.6" height="7.6" rx="1.2" fill="#4CC2FF"/>
  <rect x="9.9" y="9.9" width="7.6" height="7.6" rx="1.2" fill="#4CC2FF"/>
</svg>""",
}

ICONS = [
    ("back", "back.svg", 16),
    ("forward", "forward.svg", 16),
    ("up", "up.svg", 16),
    ("refresh", "refresh.svg", 16),
    ("new", "new.svg", 16),
    ("copy", "copy.svg", 16),
    ("cut", "cut.svg", 16),
    ("paste", "paste.svg", 16),
    ("rename", "rename.svg", 16),
    ("delete", "delete.svg", 16),
    ("share", "share.svg", 16),
    ("folder", "folder.svg", 16),
    ("monitor", "monitor.svg", 16),
    ("chevron", "chevron-down.svg", 16),
    ("search", None, 16),
    ("start", None, 18),
]


# ---------------------------------------------------------------- 颜色

def parse_color(c, opacity=1.0):
    c = c.strip()
    if c.startswith("url("):
        return ("url", c[c.index("#") + 1:c.index(")")])
    if c == "none":
        return None
    if c.startswith("#"):
        h = c[1:]
        if len(h) == 3:
            h = "".join(ch * 2 for ch in h)
        r, g, b = int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16)
        a = int(h[6:8], 16) if len(h) >= 8 else 255
        return (r, g, b, int(a * opacity))
    m = re.match(r"rgba?\(([^)]*)\)", c)
    if m:
        parts = [p.strip() for p in m.group(1).replace("/", ",").split(",")]
        vals = [float(x) for x in parts[:4]]
        r, g, b = int(vals[0]), int(vals[1]), int(vals[2])
        a = vals[3] if len(vals) > 3 else 1.0
        return (r, g, b, int(255 * a * opacity))
    named = {"white": (255, 255, 255), "black": (0, 0, 0),
             "red": (255, 0, 0), "none": None}
    if c.lower() in named and named[c.lower()]:
        r, g, b = named[c.lower()]
        return (r, g, b, int(255 * opacity))
    return (255, 255, 255, int(255 * opacity))


# ---------------------------------------------------------------- 路径解析

NUM = re.compile(r"[-+]?(?:\d*\.\d+|\d+\.?\d*)(?:[eE][-+]?\d+)?")


def tokenize(d):
    out = []
    i = 0
    n = len(d)
    while i < n:
        ch = d[i]
        if ch in "MmLlHhVvCcSsQqTtAaZz":
            out.append(ch)
            i += 1
        elif ch in " ,\t\r\n":
            i += 1
        else:
            m = NUM.match(d, i)
            if not m:
                i += 1
                continue
            out.append(float(m.group(0)))
            i = m.end()
    return out


def arc_points(x0, y0, rx, ry, phi_deg, large, sweep, x1, y1, steps=24):
    if rx == 0 or ry == 0:
        return [(x1, y1)]
    phi = math.radians(phi_deg)
    cosf, sinf = math.cos(phi), math.sin(phi)
    dx2 = (x0 - x1) / 2.0
    dy2 = (y0 - y1) / 2.0
    x1p = cosf * dx2 + sinf * dy2
    y1p = -sinf * dx2 + cosf * dy2
    rx, ry = abs(rx), abs(ry)
    lam = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry)
    if lam > 1:
        s = math.sqrt(lam)
        rx *= s
        ry *= s
    num = rx * rx * ry * ry - rx * rx * y1p * y1p - ry * ry * x1p * x1p
    den = rx * rx * y1p * y1p + ry * ry * x1p * x1p
    coef = math.sqrt(max(num / den, 0.0)) if den else 0.0
    if large == sweep:
        coef = -coef
    cxp = coef * rx * y1p / ry
    cyp = -coef * ry * x1p / rx
    cx = cosf * cxp - sinf * cyp + (x0 + x1) / 2.0
    cy = sinf * cxp + cosf * cyp + (y0 + y1) / 2.0

    def ang(ux, uy, vx, vy):
        d = math.hypot(ux, uy) * math.hypot(vx, vy)
        if d == 0:
            return 0.0
        c = max(-1.0, min(1.0, (ux * vx + uy * vy) / d))
        a = math.acos(c)
        return -a if ux * vy - uy * vx < 0 else a

    theta1 = ang(1, 0, (x1p - cxp) / rx, (y1p - cyp) / ry)
    dtheta = ang((x1p - cxp) / rx, (y1p - cyp) / ry,
                 (-x1p - cxp) / rx, (-y1p - cyp) / ry)
    if not sweep and dtheta > 0:
        dtheta -= 2 * math.pi
    if sweep and dtheta < 0:
        dtheta += 2 * math.pi

    pts = []
    for i in range(1, steps + 1):
        t = theta1 + dtheta * i / steps
        px = cosf * rx * math.cos(t) - sinf * ry * math.sin(t) + cx
        py = sinf * rx * math.cos(t) + cosf * ry * math.sin(t) + cy
        pts.append((px, py))
    return pts


def path_to_subpaths(d, steps=12):
    toks = tokenize(d)
    subpaths = []
    cur = []
    x = y = 0.0
    sx = sy = 0.0
    i = 0
    cmd = None
    last_ctrl = None

    def add(pt):
        cur.append(pt)

    while i < len(toks):
        t = toks[i]
        if isinstance(t, str):
            cmd = t
            i += 1
            if cmd in ("Z", "z"):
                if cur:
                    cur.append((sx, sy))
                    subpaths.append(cur)
                    cur = []
                x, y = sx, sy
                last_ctrl = None
                continue
        if cmd is None:
            break

        rel = cmd.islower()
        c = cmd.upper()

        def num(k):
            nonlocal i
            v = toks[i + k]
            return v

        try:
            if c == "M":
                nx, ny = num(0), num(1)
                i += 2
                if rel:
                    nx, ny = x + nx, y + ny
                if cur:
                    subpaths.append(cur)
                cur = [(nx, ny)]
                x, y = nx, ny
                sx, sy = nx, ny
                cmd = "l" if rel else "L"
                last_ctrl = None
            elif c == "L":
                nx, ny = num(0), num(1)
                i += 2
                if rel:
                    nx, ny = x + nx, y + ny
                add((nx, ny))
                x, y = nx, ny
                last_ctrl = None
            elif c == "H":
                nx = num(0)
                i += 1
                if rel:
                    nx = x + nx
                add((nx, y))
                x = nx
                last_ctrl = None
            elif c == "V":
                ny = num(0)
                i += 1
                if rel:
                    ny = y + ny
                add((x, ny))
                y = ny
                last_ctrl = None
            elif c in ("C", "S"):
                if c == "C":
                    x1, y1, x2, y2, nx, ny = (num(k) for k in range(6))
                    i += 6
                    if rel:
                        x1, y1, x2, y2, nx, ny = (x + x1, y + y1, x + x2, y + y2,
                                                 x + nx, y + ny)
                else:
                    x2, y2, nx, ny = (num(k) for k in range(4))
                    i += 4
                    if rel:
                        x2, y2, nx, ny = x + x2, y + y2, x + nx, y + ny
                    if last_ctrl:
                        x1, y1 = 2 * x - last_ctrl[0], 2 * y - last_ctrl[1]
                    else:
                        x1, y1 = x, y
                for k in range(1, steps + 1):
                    u = k / steps
                    mu = 1 - u
                    px = (mu ** 3) * x + 3 * (mu ** 2) * u * x1 + \
                         3 * mu * (u ** 2) * x2 + (u ** 3) * nx
                    py = (mu ** 3) * y + 3 * (mu ** 2) * u * y1 + \
                         3 * mu * (u ** 2) * y2 + (u ** 3) * ny
                    add((px, py))
                last_ctrl = (x2, y2)
                x, y = nx, ny
            elif c in ("Q", "T"):
                if c == "Q":
                    x1, y1, nx, ny = (num(k) for k in range(4))
                    i += 4
                    if rel:
                        x1, y1, nx, ny = x + x1, y + y1, x + nx, y + ny
                else:
                    nx, ny = num(0), num(1)
                    i += 2
                    if rel:
                        nx, ny = x + nx, y + ny
                    if last_ctrl:
                        x1, y1 = 2 * x - last_ctrl[0], 2 * y - last_ctrl[1]
                    else:
                        x1, y1 = x, y
                for k in range(1, steps + 1):
                    u = k / steps
                    mu = 1 - u
                    px = mu * mu * x + 2 * mu * u * x1 + u * u * nx
                    py = mu * mu * y + 2 * mu * u * y1 + u * u * ny
                    add((px, py))
                last_ctrl = (x1, y1)
                x, y = nx, ny
            elif c == "A":
                rx, ry, rot, large, sweep, nx, ny = (num(k) for k in range(7))
                i += 7
                if rel:
                    nx, ny = x + nx, y + ny
                for p in arc_points(x, y, rx, ry, rot, int(large), int(sweep), nx, ny):
                    add(p)
                x, y = nx, ny
                last_ctrl = None
            else:
                i += 1
        except (IndexError, TypeError):
            break

    if len(cur) > 1:
        subpaths.append(cur)
    return subpaths


# ---------------------------------------------------------------- 光栅化

class Canvas:
    def __init__(self, size, ss):
        self.n = size * ss
        self.px = bytearray(self.n * self.n * 4)

    def blend(self, x, y, rgba):
        if x < 0 or y < 0 or x >= self.n or y >= self.n:
            return
        r, g, b, a = rgba
        if a <= 0:
            return
        o = (y * self.n + x) * 4
        da = self.px[o + 3]
        if a >= 255 and da == 0:
            self.px[o] = r
            self.px[o + 1] = g
            self.px[o + 2] = b
            self.px[o + 3] = 255
            return
        # src-over（straight alpha）
        sa = a / 255.0
        da_f = da / 255.0
        oa = sa + da_f * (1 - sa)
        if oa <= 0:
            return
        for k, sv in enumerate((r, g, b)):
            dv = self.px[o + k]
            self.px[o + k] = int(round((sv * sa + dv * da_f * (1 - sa)) / oa))
        self.px[o + 3] = int(round(oa * 255))

    def fill_polygon(self, pts, color, rule="nonzero", gradient=None):
        if len(pts) < 3:
            return
        ys = [p[1] for p in pts]
        y0 = max(0, int(math.floor(min(ys))))
        y1 = min(self.n - 1, int(math.ceil(max(ys))))
        edges = []
        m = len(pts)
        for k in range(m):
            ax, ay = pts[k]
            bx, by = pts[(k + 1) % m]
            if ay != by:
                edges.append((ax, ay, bx, by))
        for py in range(y0, y1 + 1):
            yc = py + 0.5
            xs = []
            for (ax, ay, bx, by) in edges:
                if (ay <= yc < by) or (by <= yc < ay):
                    t = (yc - ay) / (by - ay)
                    xs.append((ax + t * (bx - ax), 1 if by > ay else -1))
            if not xs:
                continue
            xs.sort()
            if rule == "evenodd":
                for k in range(0, len(xs) - 1, 2):
                    self._span(py, xs[k][0], xs[k + 1][0], color, gradient)
            else:
                wind = 0
                start = None
                for (xpos, w) in xs:
                    if wind == 0:
                        start = xpos
                    wind += w
                    if wind == 0 and start is not None:
                        self._span(py, start, xpos, color, gradient)
                        start = None

    def _span(self, py, xa, xb, color, gradient):
        if xb < xa:
            xa, xb = xb, xa
        ia = max(0, int(math.floor(xa)))
        ib = min(self.n - 1, int(math.ceil(xb)) - 1)
        for px in range(ia, ib + 1):
            c = gradient(px + 0.5, py + 0.5) if gradient else color
            self.blend(px, py, c)

    def stroke_polyline(self, pts, color, width, closed=False, gradient=None):
        if width <= 0 or len(pts) < 2:
            return
        hw = width / 2.0
        segs = list(zip(pts, pts[1:]))
        if closed and len(pts) > 2:
            segs.append((pts[-1], pts[0]))
        for (a, b) in segs:
            ax, ay = a
            bx, by = b
            dx, dy = bx - ax, by - ay
            ln = math.hypot(dx, dy)
            if ln < 1e-6:
                continue
            nx, ny = -dy / ln * hw, dx / ln * hw
            quad = [(ax + nx, ay + ny), (bx + nx, by + ny),
                    (bx - nx, by - ny), (ax - nx, ay - ny)]
            self.fill_polygon(quad, color, gradient=gradient)
        # 圆头
        r = hw
        for (px, py) in ([pts[0], pts[-1]] if not closed else pts):
            self.fill_circle(px, py, r, color, gradient)

    def fill_circle(self, cx, cy, r, color, gradient=None):
        y0 = max(0, int(math.floor(cy - r)))
        y1 = min(self.n - 1, int(math.ceil(cy + r)))
        for py in range(y0, y1 + 1):
            dy = py + 0.5 - cy
            if abs(dy) > r:
                continue
            dx = math.sqrt(max(0.0, r * r - dy * dy))
            self._span(py, cx - dx, cx + dx, color, gradient)


def make_gradient(grad, bbox):
    x1, y1, x2, y2, stops, user_units = grad
    bx, by, bw, bh = bbox
    if not user_units:
        x1 = bx + x1 * bw
        y1 = by + y1 * bh
        x2 = bx + x2 * bw
        y2 = by + y2 * bh
    dx, dy = x2 - x1, y2 - y1
    denom = dx * dx + dy * dy
    if denom <= 0:
        c = stops[-1][1]
        return lambda x, y: c

    def f(px, py):
        t = ((px - x1) * dx + (py - y1) * dy) / denom
        t = max(0.0, min(1.0, t))
        lo = stops[0]
        for k in range(1, len(stops)):
            hi = stops[k]
            if t <= hi[0]:
                span = hi[0] - lo[0]
                u = 0.0 if span <= 0 else (t - lo[0]) / span
                c0, c1 = lo[1], hi[1]
                return (int(c0[0] + (c1[0] - c0[0]) * u),
                        int(c0[1] + (c1[1] - c0[1]) * u),
                        int(c0[2] + (c1[2] - c0[2]) * u),
                        int(c0[3] + (c1[3] - c0[3]) * u))
            lo = hi
        return stops[-1][1]

    return f


def render(svg_text, size):
    root_el = ET.fromstring(svg_text)
    vb = root_el.get("viewBox") or "0 0 16 16"
    vx, vy, vw, vh = [float(v) for v in re.split(r"[ ,]+", vb.strip())]

    gradients = {}
    for el in root_el.iter():
        tag = el.tag.split("}")[-1]
        if tag == "linearGradient":
            gid = el.get("id")
            stops = []
            for s in el:
                if s.tag.split("}")[-1] != "stop":
                    continue
                off = s.get("offset", "0")
                off = float(off[:-1]) / 100.0 if off.endswith("%") else float(off)
                c = parse_color(s.get("stop-color", "#000"),
                                float(s.get("stop-opacity", "1")))
                stops.append((off, c))
            if not stops:
                continue
            stops.sort(key=lambda z: z[0])
            gradients[gid] = (
                float(el.get("x1", "0")), float(el.get("y1", "0")),
                float(el.get("x2", "1")), float(el.get("y2", "0")),
                stops, el.get("gradientUnits") == "userSpaceOnUse")

    n = size * SS
    cv = Canvas(size, SS)
    scale = n / vw

    def walk(el, style):
        tag = el.tag.split("}")[-1]
        st = dict(style)
        for key in ("fill", "stroke", "stroke-width", "fill-opacity",
                    "stroke-opacity", "fill-rule", "opacity"):
            v = el.get(key)
            if v is not None:
                st[key] = v
        if tag == "defs":
            return
        if tag in ("path", "rect", "circle", "ellipse", "line", "polygon"):
            fill_op = float(st.get("fill-opacity", "1"))
            stroke_op = float(st.get("stroke-opacity", "1"))
            fill_raw = st.get("fill", "#000")
            stroke_raw = st.get("stroke", "none")
            rule = st.get("fill-rule", "nonzero")

            bbox = (0.0, 0.0, vw, vh)
            grad_fn = None
            fill = None
            if fill_raw.startswith("url("):
                gid = fill_raw[fill_raw.index("#") + 1:fill_raw.rindex(")")]
                if gid in gradients:
                    grad_fn = make_gradient(gradients[gid], bbox)
                    fill = (0, 0, 0, 255)
            else:
                fill = parse_color(fill_raw, fill_op)
            if fill and fill_op < 1 and not grad_fn:
                fill = (fill[0], fill[1], fill[2], int(fill[3] * 1.0))
            stroke = parse_color(stroke_raw, stroke_op)
            sw = float(st.get("stroke-width", "1")) if stroke else 0.0

            def xf(p):
                return ((p[0] - vx) * scale, (p[1] - vy) * scale)

            subpaths = []
            if tag == "path":
                subpaths = path_to_subpaths(el.get("d", ""))
            elif tag == "rect":
                x = float(el.get("x", "0"))
                y = float(el.get("y", "0"))
                w = float(el.get("width", "0"))
                h = float(el.get("height", "0"))
                rx = float(el.get("rx", el.get("ry", "0")) or 0)
                if rx > 0:
                    r = min(rx, w / 2, h / 2)
                    subpaths = [path_to_subpaths(
                        f"M{x + r} {y}H{x + w - r}A{r} {r} 0 0 1 {x + w} {y + r}"
                        f"V{y + h - r}A{r} {r} 0 0 1 {x + w - r} {y + h}"
                        f"H{x + r}A{r} {r} 0 0 1 {x} {y + h - r}"
                        f"V{y + r}A{r} {r} 0 0 1 {x + r} {y}Z")[0]]
                else:
                    subpaths = [[(x, y), (x + w, y), (x + w, y + h), (x, y + h)]]
            elif tag == "circle":
                cx = float(el.get("cx", "0"))
                cy = float(el.get("cy", "0"))
                r = float(el.get("r", "0"))
                subpaths = [[(cx + r * math.cos(a * math.pi / 24),
                              cy + r * math.sin(a * math.pi / 24))
                             for a in range(48)]]
            elif tag == "ellipse":
                cx = float(el.get("cx", "0"))
                cy = float(el.get("cy", "0"))
                rx = float(el.get("rx", "0"))
                ry = float(el.get("ry", "0"))
                subpaths = [[(cx + rx * math.cos(a * math.pi / 24),
                              cy + ry * math.sin(a * math.pi / 24))
                             for a in range(48)]]
            elif tag == "line":
                subpaths = [[(float(el.get("x1", "0")), float(el.get("y1", "0"))),
                             (float(el.get("x2", "0")), float(el.get("y2", "0")))]]
            elif tag == "polygon":
                pts = [float(v) for v in re.split(r"[ ,]+", el.get("points", "").strip())]
                subpaths = [[(pts[k], pts[k + 1]) for k in range(0, len(pts) - 1, 2)]]

            if not st.get("transform"):
                for sp in subpaths:
                    pts = [xf(p) for p in sp]
                    if tag == "line":
                        if stroke:
                            cv.stroke_polyline(pts, stroke, sw * scale)
                        continue
                    if fill and len(pts) > 2:
                        cv.fill_polygon(pts, fill, rule, grad_fn)
                    if stroke:
                        cv.stroke_polyline(pts, stroke, sw * scale,
                                           closed=(tag != "path"))
        for child in el:
            walk(child, st)

    walk(root_el, {})
    return downsample(cv, size, SS)


def downsample(cv, size, ss):
    out = bytearray(size * size * 4)
    for y in range(size):
        for x in range(size):
            r = g = b = a = 0
            for sy in range(ss):
                for sx in range(ss):
                    o = ((y * ss + sy) * cv.n + (x * ss + sx)) * 4
                    al = cv.px[o + 3]
                    r += cv.px[o] * al
                    g += cv.px[o + 1] * al
                    b += cv.px[o + 2] * al
                    a += al
            n = ss * ss
            al = a // n
            if al == 0:
                continue
            o = (y * size + x) * 4
            out[o] = min(255, r // a)
            out[o + 1] = min(255, g // a)
            out[o + 2] = min(255, b // a)
            out[o + 3] = al
    return out


def emit(name, size, rgba):
    lines = ["static const uint32_t fm_icon_%s[%d] __attribute__((unused)) = {" %
             (name, size * size)]
    for y in range(size):
        row = []
        for x in range(size):
            o = (y * size + x) * 4
            v = (rgba[o + 3] << 24) | (rgba[o] << 16) | (rgba[o + 1] << 8) | rgba[o + 2]
            row.append("0x%08X" % v)
        lines.append("    " + ",".join(row) + ",")
    lines.append("};")
    return "\n".join(lines)


def main():
    out = ["/* 由 tools/svg2icons.py 生成，勿手改。0xAARRGGBB，直通 alpha。 */",
           "#ifndef FM_ICONS_H", "#define FM_ICONS_H", "",
           "#include <stdint.h>", "",
           "#define FM_ICON_SIZE 16", ""]
    for name, fname, size in ICONS:
        if fname:
            path = os.path.join(ICON_DIR, fname)
            with open(path, encoding="utf-8") as f:
                text = f.read()
        else:
            text = EXTRA_SVGS[name]
        rgba = render(text, size)
        out.append("/* %s:%d */" % (name, size))
        out.append(emit(name, size, rgba))
        out.append("")
    out.append("#endif")
    dest = os.path.join(ROOT, "user", "fm_icons.h")
    with open(dest, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(out))
    print("wrote", dest, sum(1 for _ in ICONS), "icons")


if __name__ == "__main__":
    main()
