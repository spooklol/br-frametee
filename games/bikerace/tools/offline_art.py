"""Art for the Bike Race Offline mod's Magnet, Monster and Plane bikes (custom slots 1-3), and for the
Phase Monster Plane and Phase Magnet Plane bikes (slots 4 and 5) made from theirs.

Copies the mod's own pictures from its game/assets/max folder and draws the parts the mod paints in code
at run time (MaxMonsterArt: tire, shock piston and coil housing; MaxPlaneArt: tire), the same shapes and
colours, into <data dir>/offline_assets/, where the Bike Race module looks for them. That folder is not
touched by "Remove APKs" or a reimport.

    python offline_art.py "<Bike race OFFLINE folder>" "<frametee build>/data/games/bikerace"

Needs Pillow.
"""
import math
import os
import shutil
import sys

from PIL import Image, ImageDraw

SS = 8  # supersampling: the mod's Paint is antialiased

COPIED = ["magnet_body.png", "magnet_wheel.png", "monster-bike-body.png", "plane-bike-body.png",
          "phase_body.png", "phase_wheel.png"]


def argb(c):
    c &= 0xFFFFFFFF
    return ((c >> 16) & 255, (c >> 8) & 255, c & 255, (c >> 24) & 255)


class Canvas:
    """The bits of android.graphics.Canvas the mod uses: translate, rotate (degrees, clockwise on screen),
    filled circles, round rects and paths, and round-capped, round-joined strokes."""

    def __init__(self, w, h):
        self.w, self.h = w, h
        self.img = Image.new("RGBA", (w * SS, h * SS), (0, 0, 0, 0))
        self.d = ImageDraw.Draw(self.img)
        self.m = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0]  # x' = a x + b y + c, y' = d x + e y + f
        self.stack = []

    def save(self):
        self.stack.append(list(self.m))

    def restore(self):
        self.m = self.stack.pop()

    def translate(self, x, y):
        a, b, c, d, e, f = self.m
        self.m = [a, b, a * x + b * y + c, d, e, d * x + e * y + f]

    def rotate(self, deg, px=None, py=None):
        if px is not None:
            self.translate(px, py)
        r = math.radians(deg)
        cs, sn = math.cos(r), math.sin(r)
        a, b, c, d, e, f = self.m
        self.m = [a * cs + b * sn, -a * sn + b * cs, c, d * cs + e * sn, -d * sn + e * cs, f]
        if px is not None:
            self.translate(-px, -py)

    def pt(self, x, y):
        a, b, c, d, e, f = self.m
        return ((a * x + b * y + c) * SS, (d * x + e * y + f) * SS)

    def circle(self, x, y, r, color):
        cx, cy = self.pt(x, y)
        r *= SS
        self.d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=argb(color))

    def poly(self, pts, color):
        self.d.polygon([self.pt(x, y) for x, y in pts], fill=argb(color))

    def round_rect(self, l, t, r, b, rad, color):
        rad = max(0.0, min(rad, (r - l) / 2, (b - t) / 2))
        pts = []
        for cx, cy, start in ((r - rad, t + rad, -90), (r - rad, b - rad, 0), (l + rad, b - rad, 90), (l + rad, t + rad, 180)):
            for k in range(17):
                a = math.radians(start + 90 * k / 16)
                pts.append((cx + rad * math.cos(a), cy + rad * math.sin(a)))
        self.poly(pts, color)

    def stroke(self, pts, width, color):
        h = width / 2
        for (x0, y0), (x1, y1) in zip(pts, pts[1:]):
            dx, dy = x1 - x0, y1 - y0
            n = math.hypot(dx, dy) or 1.0
            nx, ny = -dy / n * h, dx / n * h
            self.poly([(x0 + nx, y0 + ny), (x1 + nx, y1 + ny), (x1 - nx, y1 - ny), (x0 - nx, y0 - ny)], color)
        for x, y in pts:
            self.circle(x, y, h, color)

    def image(self):
        return self.img.convert("RGBa").resize((self.w, self.h), Image.BOX).convert("RGBA")


def band(c, l, t, r, b, rad, color):
    c.round_rect(l, t, r, b, rad, color)


def monster_piston():
    c = Canvas(128, 44)
    path = [(6.0, 10.0), (118.0, 22.0), (6.0, 34.0)]
    c.stroke(path, 11.0, -13623258)
    c.stroke(path, 7.0, -6582137)
    c.circle(118.0, 22.0, 9.0, -13623258)
    c.circle(118.0, 22.0, 6.0, -5464172)
    c.circle(118.0, 22.0, 3.0, -10397866)
    return c.image()


def monster_housing():
    c = Canvas(76, 40)
    band(c, 0.0, 7.0, 75.0, 33.0, 9.0, -13623258)
    band(c, 2.0, 10.0, 73.0, 30.0, 7.0, -11315109)
    band(c, 4.0, 11.0, 70.0, 17.0, 3.0, -7169381)
    zig = [(10.0, 26.0)]
    for i in range(4):
        f = i * 13 + 10
        zig += [(f + 7.0, 13.0), (f + 13.0, 26.0)]
    c.stroke(zig, 7.0, -13623258)
    c.stroke(zig, 4.0, -3756172)
    band(c, 67.0, 7.0, 75.0, 33.0, 3.0, -13623258)
    band(c, 68.0, 10.0, 73.0, 28.0, 2.0, -3950165)
    return c.image()


def monster_tire():
    c = Canvas(128, 128)
    c.translate(64.0, 64.0)
    c.circle(0.0, 0.0, 60.0, -14673124)
    lug = [(-8.0, -56.0), (-6.0, -63.5), (6.0, -63.5), (8.0, -56.0)]
    for _ in range(16):
        c.poly(lug, -14673124)
        band(c, -5.0, -61.0, 5.0, -54.0, 1.0, -11844028)
        c.rotate(22.5)
    for r, col in ((55.0, -14080986), (50.0, -12896972), (46.0, -14146780), (34.0, -14607328), (30.0, -6845824), (25.0, -13423570)):
        c.circle(0.0, 0.0, r, col)
    for _ in range(4):
        band(c, -5.0, -27.0, 5.0, -8.0, 2.0, -6253432)
        c.circle(0.0, -19.0, 2.3, -9872041)
        c.rotate(90.0)
    for r, col in ((12.0, -14673122), (8.0, -5792883), (3.0, -11647676)):
        c.circle(0.0, 0.0, r, col)
    return c.image()


def recolor_plane(plane, blue, helmet, trim):
    """The Plane's body repainted: its blue paint and suit to `blue`, its yellow to `helmet` in the top part of
    the picture (the helmet) and to `trim` below it (stripes, fins, nose). Each colour is (hue degrees,
    saturation factor, value factor); shading and outlines stay as they are."""
    import colorsys
    img = plane.convert("RGBA")
    px = img.load()
    for y in range(img.height):
        for x in range(img.width):
            r, g, b, a = px[x, y]
            if a == 0:
                continue
            h, s, v = colorsys.rgb_to_hsv(r / 255, g / 255, b / 255)
            deg = h * 360
            if s > 0.25 and 190 <= deg <= 260:
                to = blue
            elif s > 0.3 and 30 <= deg <= 70:
                to = helmet if y < img.height * 0.45 else trim
            else:
                continue
            r2, g2, b2 = colorsys.hsv_to_rgb(to[0] / 360, min(1.0, s * to[1]), min(1.0, v * to[2]))
            px[x, y] = (round(r2 * 255), round(g2 * 255), round(b2 * 255), a)
    return img


BONE = (40, 0.18, 1.02)


def phase_monster_plane_body(plane):
    """Phase's colours: red paint and suit, bone helmet and trim (Phase rides a skull)."""
    return recolor_plane(plane, (355, 1.05, 0.92), BONE, BONE)


def phase_magnet_plane_body(plane):
    """The Magnet's navy and cyan, with Phase's bone skull for a helmet."""
    return recolor_plane(plane, (228, 1.1, 0.62), BONE, (186, 1.25, 1.1))


def plane_tire():
    c = Canvas(64, 64)
    for r, col in ((31.5, -14213863), (27.0, -12500924), (23.0, -13619923), (16.0, -14607333), (13.5, -4475992), (9.2, -8422273)):
        c.circle(32.0, 32.0, r, col)
    for _ in range(3):
        c.circle(32.0, 21.5, 1.7, -1121590)
        c.rotate(120.0, 32.0, 32.0)
    c.circle(32.0, 32.0, 5.5, -11908267)
    return c.image()


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    src = os.path.join(sys.argv[1], "game", "assets", "max")
    out = os.path.join(sys.argv[2], "offline_assets")
    os.makedirs(out, exist_ok=True)
    for name in COPIED:
        path = os.path.join(src, name)
        Image.open(path).verify()  # a real picture, before it is copied
        shutil.copyfile(path, os.path.join(out, name))
    drawn = {"monster_tire.png": monster_tire, "monster_piston.png": monster_piston,
             "monster_housing.png": monster_housing, "plane_tire.png": plane_tire}
    for name, make in drawn.items():
        make().save(os.path.join(out, name))
    plane = Image.open(os.path.join(src, "plane-bike-body.png"))
    mixed = {"phase-monster-plane-body.png": phase_monster_plane_body, "phase-magnet-plane-body.png": phase_magnet_plane_body}
    for name, make in mixed.items():
        make(plane).save(os.path.join(out, name))
    print("wrote %d files to %s" % (len(COPIED) + len(drawn) + len(mixed), out))


if __name__ == "__main__":
    main()
