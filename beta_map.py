#!/usr/bin/env python3
"""beta-map: an isometric web map of a Minecraft Beta world (the McRegion format, Beta 1.3 to 1.8).

    python beta_map.py WORLD OUT [--title NAME] [--places FILE] [--spawn X,Z] [--live URL] [--jobs N]

WORLD is the world folder (the one with level.dat and region/). OUT gets a complete static website: open
OUT/index.html through any web server, or push OUT to GitHub Pages. Run it again whenever you want a fresh map;
unchanged regions come from a cache next to OUT (OUT-cache), so later runs are much faster.

What it draws:
  iso0..iso3, nether-iso0..3   the world as little 4 px cubes, seen from the four directions (the main view)
  iso*-torches                 torch flames, in their own see-through tiles over the main view
  iso0-night..iso3-night       (--night) the Overworld at night, lit by the light the world saves with its blocks
  flat, nether, flat-night     top-down pictures, 1 px per block (the minimap)
  height, nether-height        each column's top block height (red) and whether there's a column (green), so the
                               page can put coordinates, places and players exactly on the 3D view
Only reads the world; safe to run on a live server's world, but a copy (or a backup) gives a cleaner picture.
The drawing is done by beta-map-draw (beta-map-draw.c), which this script builds on its first run with the C
compiler (cc, gcc or clang; zlib needed). Without a compiler it draws in Python: the same map, much slower."""
import argparse, datetime, glob, gzip, hashlib, io, json, multiprocessing, os, re, shutil, struct, subprocess, sys, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
WEB = os.path.join(HERE, 'web')
VERSION = '3'                                       # bump when the drawing changes: the cache is redrawn (3: block kinds,
                                                    # biome colours, slab and stair shapes, corner shadows)
T, MIN_ZOOM = 512, -4
# Where there's no world: the game's own fog colour (Beta 1.7.3: Overworld daytime fog 0.753, 0.847, 1.0; Nether
# 0.2, 0.03, 0.03), as in beta-map-draw.c; and for the night layers, the Overworld's fog at midnight. Nether layers
# are the ones with "nether" in their name, night layers the ones with "night".
BGS = ((192, 216, 255), (51, 8, 8), (11, 12, 22))
def bg_for(nether): return bytes(BGS[1 if nether else 0])
def bg_of(path):
    name = os.path.basename(os.path.normpath(path))
    return bytes(BGS[1 if 'nether' in name else 2 if 'night' in name else 0])

# ---------------------------------------------------------------- colours (Beta 1.7.3 block ids)
COL = {1: (125, 125, 125), 2: (106, 160, 64), 3: (134, 96, 67), 4: (112, 112, 112), 5: (180, 144, 90), 7: (60, 60, 60),
       8: (48, 86, 200), 9: (48, 86, 200), 10: (214, 96, 20), 11: (214, 96, 20), 12: (219, 211, 160), 13: (136, 126, 126),
       14: (150, 140, 110), 15: (140, 128, 120), 16: (100, 100, 100), 17: (102, 81, 50), 18: (56, 108, 36),
       19: (195, 195, 80), 20: (205, 232, 240), 21: (100, 110, 150), 22: (30, 67, 140), 23: (110, 110, 110),
       24: (216, 203, 155), 25: (100, 67, 50), 26: (160, 35, 35), 27: (150, 120, 80), 28: (150, 120, 80),
       29: (110, 110, 90), 30: (220, 220, 220), 33: (110, 110, 90), 34: (110, 110, 90), 35: (222, 222, 222),
       41: (250, 215, 60), 42: (220, 220, 220), 43: (165, 165, 165), 44: (165, 165, 165), 45: (150, 80, 65),
       46: (200, 60, 40), 47: (120, 90, 50), 48: (80, 110, 80), 49: (24, 20, 36), 51: (240, 140, 30), 52: (30, 50, 70),
       53: (180, 144, 90), 54: (150, 105, 40), 56: (129, 140, 143), 57: (100, 220, 215), 58: (140, 95, 55),
       59: (150, 170, 50), 60: (110, 75, 45), 61: (95, 95, 95), 62: (95, 95, 95), 64: (150, 115, 70),
       65: (160, 125, 75), 67: (112, 112, 112), 71: (190, 190, 190), 73: (132, 107, 107), 74: (132, 107, 107),
       78: (240, 250, 250), 79: (165, 195, 245), 80: (240, 250, 250), 81: (20, 120, 30), 82: (160, 165, 180),
       83: (140, 190, 90), 84: (100, 67, 50), 85: (150, 115, 70), 86: (200, 120, 20), 87: (120, 52, 50),
       88: (85, 65, 50), 89: (245, 225, 140), 90: (130, 50, 210), 91: (220, 140, 30), 92: (230, 220, 220),
       93: (150, 150, 150), 94: (150, 150, 150), 95: (150, 105, 40), 96: (130, 100, 60)}
WOOL = [(222, 222, 222), (234, 128, 56), (190, 74, 201), (110, 140, 210), (196, 180, 30), (65, 174, 56),
        (208, 132, 153), (64, 64, 64), (155, 161, 161), (46, 110, 137), (126, 61, 181), (46, 56, 141), (79, 50, 31),
        (53, 70, 27), (150, 52, 48), (25, 22, 22)]
OTHER = (150, 150, 150)
# drawn as what's under them in the top-down pictures: too small to see from above
SEE_THROUGH = bytes(sorted({0, 6, 27, 28, 31, 32, 37, 38, 39, 40, 50, 51, 55, 63, 65, 66, 68, 69, 70, 72, 75, 76, 77}))
WATER = (8, 9)

# What the drawing works with per block is a code, not the id: ids over 96 (none in Beta) all draw alike, so they're
# 97; wool is 128 + its colour; the kinds that look different by their data value get their own codes from 144.
C_OTHER, C_WOOL = 97, 128
C_SPRUCE_LOG, C_BIRCH_LOG, C_PINE_LEAVES, C_BIRCH_LEAVES, C_SLAB = 144, 145, 146, 147, 148   # slab: + stone, sandstone, wood, cobble
C_WSTAIRS, C_CSTAIRS = 152, 156                     # + the way up: +x, -x, +z, -z
C_BED_FOOT, C_BED_HEAD, C_WHEAT, C_WET_FARM, C_TRAPDOOR = 160, 161, 162, 170, 171   # wheat: + growth 0..7
NEEDS_DATA = {17, 18, 35, 43, 44, 53, 67, 26, 59, 60, 96}


def code_of(b, m):
    """A block's code from its id and data value (4 bits)."""
    if b == 17: return C_SPRUCE_LOG if m & 3 == 1 else C_BIRCH_LOG if m & 3 == 2 else 17
    if b == 18: return C_PINE_LEAVES if m & 3 == 1 else C_BIRCH_LEAVES if m & 3 == 2 else 18
    if b == 35: return C_WOOL + m
    if b == 43: return {1: 24, 2: 5, 3: 4}.get(m & 3, 43)   # double slabs: as the full block
    if b == 44: return C_SLAB + (m & 3)
    if b == 53: return C_WSTAIRS + (m & 3)
    if b == 67: return C_CSTAIRS + (m & 3)
    if b == 26: return C_BED_HEAD if m & 8 else C_BED_FOOT
    if b == 59: return C_WHEAT + (m & 7)
    if b == 60: return C_WET_FARM if m else 60
    if b == 96: return 0 if m & 4 else C_TRAPDOOR          # open: up against a wall, too thin to see
    return C_OTHER if b > 96 else b


PLAIN = bytes(b if b <= 96 else C_OTHER for b in range(256))
def column_codes(col, data, base):
    """The codes of one column (col: its 128 ids)."""
    out = bytearray(col.translate(PLAIN))
    for b in NEEDS_DATA.intersection(col):
        y = col.find(b)
        while y != -1:
            k = base + y; out[y] = code_of(b, (data[k >> 1] >> (4 * (k & 1))) & 15); y = col.find(b, y + 1)
    return out


def code_looks():
    """(top, side) colour of every code. Log tops show the rings."""
    top = [COL.get(c, OTHER) if c < 97 else OTHER for c in range(256)]
    for i, w in enumerate(WOOL): top[C_WOOL + i] = w
    side = list(top)
    kinds = {17: ((155, 125, 77), (102, 81, 50)), C_SPRUCE_LOG: ((155, 125, 77), (60, 42, 24)),
             C_BIRCH_LOG: ((155, 125, 77), (207, 206, 201)), C_PINE_LEAVES: ((50, 79, 50),) * 2, C_BIRCH_LEAVES: ((77, 100, 51),) * 2,
             C_SLAB: ((165, 165, 165),) * 2, C_SLAB + 1: ((216, 203, 155),) * 2, C_SLAB + 2: ((180, 144, 90),) * 2,
             C_SLAB + 3: ((112, 112, 112),) * 2, C_BED_FOOT: ((143, 23, 23), (128, 45, 27)), C_BED_HEAD: ((175, 116, 117), (151, 102, 84)),
             C_WET_FARM: ((80, 52, 30),) * 2, C_TRAPDOOR: ((127, 93, 46),) * 2, 92: ((229, 206, 207), (189, 142, 114))}
    for d in range(4): kinds[C_WSTAIRS + d] = (COL[53],) * 2; kinds[C_CSTAIRS + d] = (COL[67],) * 2
    for s in range(8):                                 # wheat: green when it's planted, gold when it's ripe
        kinds[C_WHEAT + s] = (tuple((a * (7 - s) + b * s) // 7 for a, b in zip((72, 150, 40), (180, 165, 65))),) * 2
    for c, (t, s) in kinds.items(): top[c], side[c] = t, s
    return top, side
CODE_TOP, CODE_SIDE = code_looks()
# shapes: half high (slabs, beds, cake), stairs, flat on the block under them (snow cover, a shut trapdoor)
HALF = set(range(C_SLAB, C_SLAB + 4)) | {C_BED_FOOT, C_BED_HEAD, 92}
STAIRS = set(range(C_WSTAIRS, C_CSTAIRS + 4))
FLAT_ON = {78, C_TRAPDOOR}


# ---------------------------------------------------------------- biomes (grass and leaf colours)
# Beta saves no biomes: the game works out each column's temperature and rainfall from the world seed (Beta 1.7.3's
# WorldChunkManager: three layers of simplex noise, each seeded with java.util.Random(seed * a constant)), the same on
# the server and in every client. This is that, to the last bit, so the colours match the game's.
class JRand:
    M = (1 << 48) - 1
    def __init__(self, seed): self.s = (seed ^ 0x5DEECE66D) & self.M
    def next(self, bits):
        self.s = (self.s * 0x5DEECE66D + 0xB) & self.M
        v = self.s >> (48 - bits)
        return v - (1 << 32) if v >= 1 << 31 else v
    def double(self): return ((self.next(26) << 27) + self.next(27)) * (1.0 / (1 << 53))
    def int(self, n):
        if n & -n == n: return (n * self.next(31)) >> 31
        while True:
            bits = self.next(31); val = bits % n
            if bits - val + (n - 1) < 1 << 31: return val


class Simplex:
    F, G = 0.5 * (3.0 ** 0.5 - 1.0), (3.0 - 3.0 ** 0.5) / 6.0
    GRAD = ((1, 1), (-1, 1), (1, -1), (-1, -1), (1, 0), (-1, 0), (1, 0), (-1, 0), (0, 1), (0, -1), (0, 1), (0, -1))
    def __init__(self, r):
        self.ox = r.double() * 256; self.oy = r.double() * 256; r.double()   # (a third offset, unused in 2D)
        p = list(range(256))
        for i in range(256):
            j = r.int(256 - i) + i; p[i], p[j] = p[j], p[i]
        self.p = p + p
    def at(self, x, y):
        p, G = self.p, self.G
        x += self.ox; y += self.oy
        t = (x + y) * self.F; i, j = x + t, y + t
        i = int(i) if i > 0 else int(i) - 1; j = int(j) if j > 0 else int(j) - 1   # the game's own floor
        u = (i + j) * G; x0 = x - (i - u); y0 = y - (j - u)
        i1 = 1 if x0 > y0 else 0; j1 = 1 - i1
        ii, jj = i & 255, j & 255; n = 0.0
        for gx, gy, g in ((x0, y0, p[ii + p[jj]] % 12), (x0 - i1 + G, y0 - j1 + G, p[ii + i1 + p[jj + j1]] % 12),
                          (x0 - 1.0 + 2.0 * G, y0 - 1.0 + 2.0 * G, p[ii + 1 + p[jj + 1]] % 12)):
            a = 0.5 - gx * gx - gy * gy
            if a >= 0:
                a *= a; n += a * a * (self.GRAD[g][0] * gx + self.GRAD[g][1] * gy)
        return 70.0 * n


class Biomes:
    def __init__(self, seed):
        def octaves(s, n):
            s &= (1 << 64) - 1; r = JRand(s - (1 << 64) if s >= 1 << 63 else s)
            return [Simplex(r) for _ in range(n)]
        self.t, self.r, self.n = octaves(seed * 9871, 4), octaves(seed * 39811, 4), octaves(seed * 543321, 2)
    @staticmethod
    def noise(octs, x, z, sx, sz, fm):
        sx /= 1.5; sz /= 1.5; v = 0.0; f = 1.0; am = 1.0
        for o in octs:
            v += o.at(x * (sx * f), z * (sz * f)) * (0.55 / am); f *= fm; am *= 0.5
        return v
    def lookup(self, x, z):
        """(i, j) as the game looks up its colour maps: (1 - temperature) and (1 - rain * temperature), * 255."""
        t = self.noise(self.t, x, z, 0.02500000037252903, 0.02500000037252903, 0.25)
        r = self.noise(self.r, x, z, 0.05000000074505806, 0.05000000074505806, 0.3333333333333333)
        d0 = self.noise(self.n, x, z, 0.25, 0.25, 0.5882352941176471) * 1.1 + 0.5
        t = (t * 0.15 + 0.7) * (1.0 - 0.01) + d0 * 0.01
        r = (r * 0.15 + 0.5) * (1.0 - 0.002) + d0 * 0.002
        t = 1.0 - (1.0 - t) * (1.0 - t)
        t, r = min(1.0, max(0.0, t)), min(1.0, max(0.0, r))
        return int((1.0 - t) * 255.0) // 16 * 16, int((1.0 - r * t) * 255.0) // 16 * 16   # steps of 16: no visible bands, smaller pictures


# The game's colour maps as a blend of three corners (cold, dry, wet), fitted to them (within a few shades), times how
# dark the block's texture is (the rest of the colours are the textures' averages too).
GRASS_C = ((143, 178, 155), (186, 184, 84), (85, 202, 55)); LEAF_C = ((114, 158, 129), (169, 165, 41), (44, 188, 5))
def biome_rgb(cn, f, i, j): return tuple((i * cn[0][k] + (j - i) * cn[1][k] + (255 - j) * cn[2][k]) * f // 25500 for k in range(3))


def code_rgb(code, bij):
    """The top colour of a code in a column whose biome is bij ((i, j), or None without a seed)."""
    if bij and code == 2: return biome_rgb(GRASS_C, 80, *bij)
    if bij and code == 18: return biome_rgb(LEAF_C, 60, *bij)
    return CODE_TOP[code]


# ---------------------------------------------------------------- night (--night)
# Each face is lit by the light the world saved in the block in front of it (sky << 4 | block light, 0..15 each): the
# sky's light is moonlight, a cool blue (full where the sky is open), and block light (torches, lava...) is the game's
# own brightness curve, a little warm; whichever is brighter. As in beta-map-draw.c.
GAME = [(1.0 - f1) / (f1 * 3.0 + 1.0) * 0.95 + 0.05 for f1 in (1.0 - i / 15.0 for i in range(16))]
MOON, WARM = (0.24, 0.29, 0.42), (1.0, 0.96, 0.88)
def night_f(lv):
    sky, blk = lv >> 4, lv & 15
    m = max(0, sky - 11) / 4.0; b = GAME[blk] if blk else 0
    return tuple(max(MOON[i] * m, b * WARM[i]) for i in range(3))
# By day (the Overworld): the brighter of the sky's and the block light, on the game's curve, but never darker than
# 0.3 (a map, not the game: caves stay readable); the shade a little cool, full sun a little warm.
COOL, SUN = (-0.10, -0.03, 0.10), (1, 0.985, 0.95)
def day_f(lv):
    sky, blk = lv >> 4, lv & 15
    l = sky if sky > blk else blk
    g, t = 0.3 + 0.7 * GAME[l], 1 - GAME[l]
    return tuple(g * (1 + t * COOL[i]) * (SUN[i] if sky == 15 else 1) for i in range(3))
def scale3(c, f): return bytes(min(255, int(c[i] * f[i])) for i in range(3))
def column_light(sky, blk, base):
    """sky << 4 | block light, per height, of the column at base."""
    s, b = sky[base >> 1:(base >> 1) + 64], blk[base >> 1:(base >> 1) + 64]
    out = bytearray(128)
    out[0::2] = bytes((x & 15) << 4 | (y & 15) for x, y in zip(s, b))
    out[1::2] = bytes((x & 0xF0) | y >> 4 for x, y in zip(s, b))
    return out


# ---------------------------------------------------------------- NBT (reading only)
def read_tag(s, t):
    if t == 1: return struct.unpack('>b', s.read(1))[0]
    if t == 2: return struct.unpack('>h', s.read(2))[0]
    if t == 3: return struct.unpack('>i', s.read(4))[0]
    if t == 4: return struct.unpack('>q', s.read(8))[0]
    if t == 5: return struct.unpack('>f', s.read(4))[0]
    if t == 6: return struct.unpack('>d', s.read(8))[0]
    if t == 7: return bytearray(s.read(struct.unpack('>i', s.read(4))[0]))
    if t == 8: return s.read(struct.unpack('>H', s.read(2))[0]).decode('utf-8', 'replace')
    if t == 9:
        et, n = s.read(1)[0], struct.unpack('>i', s.read(4))[0]
        return [read_tag(s, et) for _ in range(n)]
    if t == 10:
        out = []
        while True:
            ct = s.read(1)[0]
            if ct == 0: return out
            name = s.read(struct.unpack('>H', s.read(2))[0]).decode('utf-8', 'replace')
            out.append((name, read_tag(s, ct)))
    if t == 11:
        n = struct.unpack('>i', s.read(4))[0]
        return list(struct.unpack('>%di' % n, s.read(4 * n)))
    raise ValueError('unknown NBT tag %d' % t)


def parse(raw):
    s = io.BytesIO(raw)
    t = s.read(1)[0]; s.read(struct.unpack('>H', s.read(2))[0])
    return read_tag(s, t)


def field(compound, name):
    return next(v for n, v in compound if n == name)


# ---------------------------------------------------------------- PNG (8 bit RGB or RGBA, no filter) in and out
def png_write(path, w, h, rgb, alpha=False):        # alpha: rgb is RGBA
    n = 4 if alpha else 3
    raw = b''.join(b'\x00' + bytes(rgb[y * w * n:(y + 1) * w * n]) for y in range(h))
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    tmp = path + '.tmp'
    with open(tmp, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6 if alpha else 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))
    os.replace(tmp, path)


def png_read(path):
    """Only our own PNGs: RGB, 8 bit, filter 0 on every row."""
    d = open(path, 'rb').read(); pos, idat, w, h = 8, b'', 0, 0
    while pos < len(d):
        n = struct.unpack('>I', d[pos:pos + 4])[0]; t = d[pos + 4:pos + 8]; body = d[pos + 8:pos + 8 + n]
        if t == b'IHDR': w, h = struct.unpack('>II', body[:8])
        elif t == b'IDAT': idat += body
        pos += 12 + n
    raw = zlib.decompress(idat); row = w * 3 + 1
    return bytearray(b''.join(raw[y * row + 1:(y + 1) * row] for y in range(h)))


# ---------------------------------------------------------------- reading region files
NO_SKY, NO_LAMPS = bytes(b'\xff' * 16384), bytes(16384)   # a chunk saved without light: open sky, no lamps
def chunks(path):
    """(chunk index 0..1023, Blocks, Data, SkyLight, BlockLight) for each readable chunk of a .mcr file."""
    data = open(path, 'rb').read()
    for i in range(1024):
        loc = struct.unpack('>I', data[4 * i:4 * i + 4])[0]
        if not loc: continue
        try:
            off = (loc >> 8) * 4096; ln = struct.unpack('>I', data[off:off + 4])[0]
            raw = data[off + 5:off + 4 + ln]
            raw = zlib.decompress(raw) if data[off + 4] == 2 else gzip.decompress(raw)
            lv = field(parse(raw), 'Level')
            light = {n: v for n, v in lv if n in ('SkyLight', 'BlockLight') and isinstance(v, bytearray) and len(v) == 16384}
            yield i, field(lv, 'Blocks'), field(lv, 'Data'), light.get('SkyLight', NO_SKY), light.get('BlockLight', NO_LAMPS)
        except Exception:
            continue                                   # a broken chunk stays blank


def top_overworld(col):
    y = len(col.rstrip(b'\x00')) - 1
    while y > 0 and col[y] in SEE_THROUGH: y -= 1
    return y


def top_nether(col):
    """The floor under the bedrock roof: down through the roof to air, then down through the air."""
    y = min(len(col.rstrip(b'\x00')) - 1, 126)
    while y > 0 and col[y] not in SEE_THROUGH: y -= 1
    while y > 0 and col[y] in SEE_THROUGH: y -= 1
    return y


def block_colour(col, data, base, y, bij=None):
    """Colour of the block at height y of one column (col: its 128 block ids). Water: blended with what's under it.
    bij: the column's biome (Biomes.lookup), or None."""
    b = col[y]
    if b in WATER:
        d = y
        while d > 0 and col[d] in WATER: d -= 1
        under = COL.get(col[d], OTHER)
        f = min(y - d, 8) / 8 * 0.3 + 0.62            # deeper water: less of the floor shows through
        w = COL[9]
        return tuple(int(w[i] * f + under[i] * (1 - f)) for i in range(3))
    k = base + y
    code = code_of(b, (data[k >> 1] >> (4 * (k & 1))) & 15)
    return code_rgb(code, bij) if code else COL.get(b, OTHER)


# ---------------------------------------------------------------- flat layers (top-down, the minimap)
def draw_flat(path, nether=False, rx=0, rz=0, seed=None, night=False):
    """rgb and heights (both 512x512 bytearrays) for one .mcr file, region (rx, rz); with night, the rgb at night
    too (or None)."""
    bg = bg_for(nether)
    biomes = Biomes(seed) if seed is not None else None; cells = {}
    rgb = bytearray(bg * (T * T)); height = bytearray(T * T); water = bytearray(T * T); seen = bytearray(T * T)
    toplit = bytearray(T * T)                          # the light over each column's top block
    top = top_nether if nether else top_overworld
    for i, blocks, meta, sky, blk in chunks(path):
        ox, oz = (i % 32) * 16, (i // 32) * 16
        for lx in range(16):
            for lz in range(16):
                base = lx * 2048 + lz * 128
                col = blocks[base:base + 128]
                y = top(col)
                if y < 0: continue
                p = (oz + lz) * T + ox + lx
                height[p] = y; water[p] = col[y] in WATER; seen[p] = 255
                # the biome once per 4 x 4 columns: it changes over tens of blocks, and a shade's step every block or
                # two would only make the pictures bigger
                wx, wz = (rx * T + ox + lx) & ~3, (rz * T + oz + lz) & ~3
                bij = cells.get((wx, wz)) if biomes else None
                if biomes and bij is None: bij = cells[(wx, wz)] = biomes.lookup(wx, wz)
                rgb[3 * p:3 * p + 3] = bytes(block_colour(col, meta, base, y, bij))
                if not nether:
                    k = base + y + 1
                    toplit[p] = ((sky[k >> 1] >> (4 * (k & 1))) & 15) << 4 | ((blk[k >> 1] >> (4 * (k & 1))) & 15) if y < 127 else 0xF0
    # shading: a block higher than the one north of it is lit, lower is in shadow (water stays flat)
    for z in range(1, T):
        for x in range(T):
            p = z * T + x
            if water[p]: continue
            dh = height[p] - height[p - T]
            if dh == 0 or rgb[3 * p:3 * p + 3] == bg: continue
            f = 1.14 if dh > 0 else 0.84
            if abs(dh) > 2: f = 1.24 if dh > 0 else 0.72
            for k in range(3): rgb[3 * p + k] = min(255, int(rgb[3 * p + k] * f))
    hp = bytearray(3 * T * T)                          # red: height of the top block; green: 255 where there's a column
    hp[0::3] = height
    hp[1::3] = seen
    nrgb = None
    if night:                                          # at night: lit by the light over the top block
        nrgb = bytearray(bytes(BGS[2]) * (T * T))
        for p in range(T * T):
            if seen[p]: nrgb[3 * p:3 * p + 3] = scale3(rgb[3 * p:3 * p + 3], night_f(toplit[p]))
    if not nether:                                     # by day: lit by the light over the top block too
        for p in range(T * T):
            if seen[p]: rgb[3 * p:3 * p + 3] = scale3(rgb[3 * p:3 * p + 3], day_f(toplit[p]))
    return rgb, hp, nrgb


def flat_job(job):
    src, out, hout, nout, nether, rx, rz, seed = job
    rgb, hp, nrgb = draw_flat(src, nether, rx, rz, seed, nout is not None)
    png_write(out, T, T, rgb)
    png_write(hout, T, T, hp)
    if nout: png_write(nout, T, T, nrgb)
    return out


# ---------------------------------------------------------------- the isometric pictures (the main view)
# A region's picture: width 2048, height 1280; block (lx, y, lz) of the region at
# X = 2 (lx - lz) + 1022, Y = (lx + lz) - 2 y + 254. Each block is a 4x4 cube: a top of 2 + 4 px, then two rows of
# left (+z) and right (+x) faces. Drawn back to front, so nearer cubes cover the ones behind.
# Four directions: view k is the world turned k quarter turns first, block (x, z) -> (-z - 1, x) each turn, so the
# same drawing code always looks from the south-east of the turned world. Region (rx, rz) -> (-rz - 1, rx), and
# inside a region (lx, lz) -> (511 - lz, lx). Blocks are drawn down to 2 under the lowest ground within NEAR blocks,
# so cliffs and the ground under overhangs show and caves don't.
IW, IH = 2048, 1280
NEAR = 12
TREE = bytes((17, 18))
# blocks (and codes) that don't hide what's behind or under them: the small ones, plus fences, glass, water and the
# ones that aren't full blocks
CLEAR = bytes(sorted(set(SEE_THROUGH) | {85, 20, 8, 9} | HALF | STAIRS | FLAT_ON))
AO = (1, 0.84, 0.72, 0.62)                         # a top pixel's shade by how many solid blocks touch it
# stairs: the high half's side (0 +x, 1 -x, 2 +z, 3 -z of the turned world) for each view and way up, and their look
STAIR_VIEW = ((0, 1, 2, 3), (2, 3, 1, 0), (1, 0, 3, 2), (3, 2, 0, 1))
STAIR_LOOK = (('..T.', '.TTT', 'TTRR', 'LLRR'), ('.T..', 'TTR.', 'LLTT', 'LLRR'), ('.T..', 'TTT.', 'LLTT', 'LLRR'),
              ('..T.', '.LTT', 'TTRR', 'LLRR'))
HALF_LOOK, FLAT_LOOK = ('....', '.TT.', 'TTTT', 'LLRR'), ('....', '....', '.TT.', 'TTTT')
SMALL = {66, 27, 28, 50, 75, 76, 85, 63, 68}       # drawn as little shapes: rails, torches, fences, signs
FLOWERS = {37: b'\xff\xe2\x28', 38: b'\xd6\x22\x22'}   # one pixel each, sticking up (dandelion, rose)
WATER_RGB, GLASS_RGB = (34, 82, 214), (205, 232, 240)
TORCH = {1: (255, 214, 80, 255), 2: (200, 40, 30, 255), 3: (100, 75, 45, 255)}   # flame, redstone flame, stick


def ground_floor(cols):
    """Per column (index lz * 512 + lx): how far down to draw, 2 under the lowest ground within NEAR blocks.
    Ground: the top block, not counting trees and see-through blocks."""
    from collections import deque
    INF = 255
    gr = [INF] * (T * T)
    for (lx, lz), c in cols.items():
        col, y = c[0], c[2]
        while y > 0 and (col[y] in CLEAR or col[y] in TREE): y -= 1
        gr[lz * T + lx] = y
    def slide(line):                                   # minimum over a window of 2 NEAR + 1, in one pass
        out, dq, n = [0] * len(line), deque(), len(line)
        for i in range(n + NEAR):
            if i < n:
                while dq and line[dq[-1]] >= line[i]: dq.pop()
                dq.append(i)
            j = i - NEAR
            if j >= 0:
                while dq[0] < j - NEAR: dq.popleft()
                out[j] = line[dq[0]]
        return out
    rows = [slide(gr[z * T:(z + 1) * T]) for z in range(T)]
    colsmin = [slide([rows[z][x] for z in range(T)]) for x in range(T)]
    return [max(0, colsmin[x][z] - 2) if colsmin[x][z] != INF else 0 for z in range(T) for x in range(T)]


def turn_local(lx, lz, k):
    for _ in range(k): lx, lz = 511 - lz, lx
    return lx, lz


def turn_region(rx, rz, k):
    for _ in range(k): rx, rz = -rz - 1, rx
    return rx, rz


def shade(c, f): return bytes(min(255, int(v * f)) for v in c)


def draw_iso(path, nether=False, k=0, rx=0, rz=0, seed=None, night=False):
    """(rgb, alpha, torches) of one region's picture in view k (region (rx, rz), unturned). alpha: 0 nothing drawn,
    255 solid, between: see-through (water or glass over nothing of this region; iso_compose blends those over the
    regions behind), with rgb premultiplied by it. Nether: cut under the bedrock roof. night: lit as at night (the
    Overworld by day: lit by the sky)."""
    lighted = night or not nether                      # (the Nether saves no sky light: drawn as it is)
    light_f = night_f if night else day_f
    rgb = bytearray(IW * IH * 3); mask = bytearray(IW * IH)
    wet = bytearray(IW * IH)                           # water pixels, and what was there before the water:
    under = bytearray(IW * IH * 3); under_a = bytearray(IW * IH)
    top = top_nether if nether else top_overworld
    biomes = Biomes(seed) if seed is not None else None
    cols = {}                                          # turned (lx, lz) -> [column bytes, codes, top, highest, world x, z]
    light = {}                                         # (lighted) turned (lx, lz) -> its column_light
    for i, blocks, meta, sky, blk in chunks(path):
        ox, oz = (i % 32) * 16, (i // 32) * 16
        for lx in range(16):
            for lz in range(16):
                base = lx * 2048 + lz * 128
                col = blocks[base:base + 128]
                y = top(col)
                if y >= 0:
                    up = y if nether else len(col.rstrip(b'\x00')) - 1   # torches, rails... above the top
                    n = turn_local(ox + lx, oz + lz, k)
                    cols[n] = [col, column_codes(col, meta, base), y, up, rx * T + ox + lx, rz * T + oz + lz]
                    if lighted: light[n] = column_light(sky, blk, base)
    bij = {}                                           # biome of a column, worked out when it's needed
    def biome(c):
        key = (c[4] & ~3, c[5] & ~3)                   # (once per 4 x 4 columns, as the fast drawer)
        if key not in bij: bij[key] = biomes.lookup(*key)
        return bij[key]
    looks = {}                                         # (top, side colour) -> (2 px top, 4 px top, 4 px sides)
    def look(c, s=None):
        v = looks.get((c, s))
        if v is None:
            t = bytes(c); l, r = shade(s or c, 0.70), shade(s or c, 0.86)
            v = looks[(c, s)] = (t * 2, t * 4, l * 2 + r * 2)
        return v
    one2, one4, zero2, zero4 = b'\xff' * 2, b'\xff' * 4, b'\x00' * 2, b'\x00' * 4

    tor = bytearray(IW * IH)                           # torch pixels, kept apart: TORCH code where a torch is the
                                                       # nearest thing, 0 elsewhere
    sprite_f = None                                    # (lighted) the light on the small shape being drawn
    def put(q, c):                                     # one opaque pixel
        rgb[3 * q:3 * q + 3] = scale3(c, sprite_f) if sprite_f else c; mask[q] = 255; wet[q] = 0; tor[q] = 0

    def blend(q, c, a, water=False):                   # one see-through pixel over what's drawn so far ("over",
        if water:                                      # premultiplied); water over water: always over what was
            if not wet[q]:                             # under the first, so overlapping water tops don't stack up
                under[3 * q:3 * q + 3] = rgb[3 * q:3 * q + 3]; under_a[q] = mask[q]; wet[q] = 1
            p0, a0 = under[3 * q:3 * q + 3], under_a[q]
        else:
            p0, a0 = rgb[3 * q:3 * q + 3], mask[q]; wet[q] = 0
        rgb[3 * q:3 * q + 3] = bytes((int(c[0] * a + p0[0] * (1 - a)), int(c[1] * a + p0[1] * (1 - a)),
                                      int(c[2] * a + p0[2] * (1 - a))))
        mask[q] = min(255, int(round(255 * a + a0 * (1 - a)))); tor[q] = 0

    def sprite(b, p):
        if b in (66, 27, 28):                          # rails: on the top of the block under them
            c = bytes((170, 140, 60)) if b == 27 else bytes((118, 98, 78))
            put(p + 2 * IW + 1, c); put(p + 2 * IW + 2, c)
            for x in range(4): put(p + 3 * IW + x, c)
        elif b in (50, 75, 76):                        # torches: a flame and a stick, in their own layer
            tor[p + IW + 1] = 1 if b == 50 else 2
            tor[p + 2 * IW + 1] = 3
        elif b in FLOWERS:                             # flowers: one pixel, just above the block under them
            put(p + IW + 1, FLOWERS[b])
        elif b == 85:                                  # fence post
            c = COL[85]
            put(p + 1, bytes(c)); put(p + 2, bytes(c))
            for r in (1, 2, 3): put(p + r * IW + 1, shade(c, 0.70)); put(p + r * IW + 2, shade(c, 0.86))
        elif b in (63, 68):                            # signs
            c = (180, 144, 90)
            put(p + IW + 1, bytes(c)); put(p + IW + 2, bytes(c))
            put(p + 2 * IW + 1, shade(c, 0.8)); put(p + 2 * IW + 2, shade(c, 0.86))
            if b == 63: put(p + 3 * IW + 1, bytes((110, 85, 55)))

    def shape(p, rows, t, l, r):                       # a 4 x 4 picture: T top, L left side, R right side, . nothing
        for y, line in enumerate(rows):
            for x, ch in enumerate(line):
                if ch != '.': put(p + y * IW + x, t if ch == 'T' else l if ch == 'L' else r)

    def darken(q, f): rgb[3 * q:3 * q + 3] = bytes(int(v * f) for v in rgb[3 * q:3 * q + 3])

    floor = ground_floor(cols)
    for (lx, lz), c in cols.items(): c.append(min(c[2], floor[lz * T + lx]))   # where its drawing starts
    def kept_lo(n, c):
        return min([c[6]] + [d[6] for d in (cols.get((n[0] + a, n[1] + b)) for a, b in ((1, 0), (-1, 0), (0, 1), (0, -1))) if d])
    def kept(n, y):
        """The code at height y of the column at n, as far as the fast drawer keeps it: from the lowest start of it and
        its four neighbours to one over its top (0 outside that, or with no column there)."""
        c = cols.get(n)
        if c is None or y > min(127, c[3] + 1): return 0
        return c[1][y] if y >= kept_lo(n, c) else 0
    def lit(n, y):
        """(lighted) The light at height y of the column at n, as the fast drawer keeps it: over what's kept is open
        sky, under it dark."""
        c = cols.get(n)
        if c is None or y > min(127, c[3] + 1): return 0xF0
        return light[n][y] if y >= kept_lo(n, c) else 0
    def elit(n, y):
        """(lighted) The light a face gets from the cell in front of it. Beta keeps no light inside slabs, stairs and
        farmland (and solid blocks): for a cell with a block and no light, the brightest around it (sky and block
        light each), from the cell over it and the four beside it."""
        v = lit(n, y)
        c = cols.get(n)
        if v or c is None or not (kept_lo(n, c) <= y <= min(127, c[3] + 1)) or not c[1][y]: return v
        lx, lz = n
        vs = (lit((lx, lz), y + 1), lit((lx - 1, lz), y), lit((lx + 1, lz), y), lit((lx, lz - 1), y), lit((lx, lz + 1), y))
        return max(q >> 4 for q in vs) << 4 | max(q & 15 for q in vs)
    ST = SEE_THROUGH
    NEXT = ((-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (1, -1), (-1, 1), (1, 1))   # for the corner shadows
    for v in range(0, 1023):                           # back to front: x + z grows towards the viewer
        for lx in range(max(0, v - 511), min(511, v) + 1):
            lz = v - lx
            c = cols.get((lx, lz))
            if c is None: continue
            col, codes, h, up = c[:4]
            f1, f2 = cols.get((lx + 1, lz)), cols.get((lx, lz + 1))
            c1 = f1[0] if f1 else None; h1 = f1[2] if f1 else -1; k1 = f1[1] if f1 else None
            c2 = f2[0] if f2 else None; h2 = f2[2] if f2 else -1; k2 = f2[1] if f2 else None
            X = 2 * (lx - lz) + 1022
            # every block from just under the lowest ground nearby up to the top that has a face open to the air
            # (or to see-through blocks): its top, or the side facing the viewer (+x or +z). Above a column's top
            # counts as open (the Nether's cut roof), and so does a missing neighbour (the edge of the region or of
            # the generated world).
            for y in range(c[6], up + 1):
                b = codes[y]
                if b == 0: continue
                p = ((lx + lz) - 2 * y + 254) * IW + X
                if b in SMALL or b in FLOWERS:
                    if lighted: sprite_f = light_f(elit((lx, lz), y))
                    sprite(b, p); sprite_f = None; continue
                if b in ST: continue
                open1 = y > h1 or k1[y] in CLEAR       # the +x side
                open2 = y > h2 or k2[y] in CLEAR       # the +z side
                water_rgb, side1, side2, glass_rgb = WATER_RGB, (34, 68, 170), (28, 56, 140), GLASS_RGB
                if lighted and (b in WATER or b == 20):   # water and glass: lit by the light over them
                    f = light_f(elit((lx, lz), y + 1))
                    water_rgb, side1, side2, glass_rgb = (scale3(v, f) for v in (water_rgb, side1, side2, glass_rgb))
                if b in WATER:
                    surface = not (y < 127 and col[y + 1] in WATER)
                    if surface:                        # the deeper, the less of the floor shows
                        d = y
                        while d > 0 and col[d] in WATER: d -= 1
                        a = 0.52 + min(y - d, 10) * 0.038
                        for q in (p + 1, p + 2, p + IW, p + IW + 1, p + IW + 2, p + IW + 3): blend(q, water_rgb, a, True)
                    # its sides only where a known neighbour is open and not water (at the region's edge the
                    # neighbour is in the next region: no side, or it shows as a seam)
                    if c1 is not None and open1 and not (y <= h1 and c1[y] in WATER):
                        for q in (p + 2 * IW + 2, p + 2 * IW + 3, p + 3 * IW + 2, p + 3 * IW + 3): blend(q, side1, 0.7, True)
                    if c2 is not None and open2 and not (y <= h2 and c2[y] in WATER):
                        for q in (p + 2 * IW, p + 2 * IW + 1, p + 3 * IW, p + 3 * IW + 1): blend(q, side2, 0.7, True)
                    continue
                if not (y == 127 or codes[y + 1] in CLEAR or open1 or open2): continue
                if b == 20:                            # glass: tinted, see-through
                    for q, f in ((p + 1, 1), (p + 2, 1), (p + IW, 1), (p + IW + 1, 1), (p + IW + 2, 1), (p + IW + 3, 1),
                                 (p + 2 * IW, .8), (p + 2 * IW + 1, .8), (p + 3 * IW, .8), (p + 3 * IW + 1, .8),
                                 (p + 2 * IW + 2, .9), (p + 2 * IW + 3, .9), (p + 3 * IW + 2, .9), (p + 3 * IW + 3, .9)):
                        blend(q, tuple(int(v * f) for v in glass_rgb), 0.38)
                    continue
                top, side = (code_rgb(b, biome(c)),) * 2 if biomes and b in (2, 18) else (CODE_TOP[b], CODE_SIDE[b])
                if b == 2 and y < 127 and codes[y + 1] == 78: side = CODE_SIDE[78]   # snowy grass: white sides
                shaped = b in HALF or b in FLAT_ON or b in STAIRS
                if lighted:                            # the top lit from above, each side by the block in front of it
                    if shaped:                         # (too low to have a side of their own)
                        ft = fl = fr = light_f(elit((lx, lz), y if b in FLAT_ON else y + 1))
                    else:
                        ft = light_f(elit((lx, lz), y + 1))
                        fr = light_f(elit((lx + 1, lz), y) if f1 else elit((lx, lz), y + 1))
                        fl = light_f(elit((lx, lz + 1), y) if f2 else elit((lx, lz), y + 1))
                    nt, nl, nr = scale3(top, ft), scale3(shade(side, 0.70), fl), scale3(shade(side, 0.86), fr)
                if shaped:
                    rows = HALF_LOOK if b in HALF else FLAT_LOOK if b in FLAT_ON else STAIR_LOOK[STAIR_VIEW[k][(b - C_WSTAIRS) & 3]]
                    if lighted: shape(p, rows, nt, nl, nr)
                    else: shape(p, rows, bytes(top), shade(side, 0.70), shade(side, 0.86))
                    continue
                t2, t4, s4 = (nt * 2, nt * 4, nl * 2 + nr * 2) if lighted else look(top, side)
                q = p
                rgb[3 * (p + 1):3 * (p + 3)] = t2; mask[p + 1:p + 3] = one2; wet[p + 1:p + 3] = zero2; tor[p + 1:p + 3] = zero2
                p += IW; rgb[3 * p:3 * (p + 4)] = t4; mask[p:p + 4] = one4; wet[p:p + 4] = zero4; tor[p:p + 4] = zero4
                p += IW; rgb[3 * p:3 * (p + 4)] = s4; mask[p:p + 4] = one4; wet[p:p + 4] = zero4; tor[p:p + 4] = zero4
                p += IW; rgb[3 * p:3 * (p + 4)] = s4; mask[p:p + 4] = one4; wet[p:p + 4] = zero4; tor[p:p + 4] = zero4
                # corner shadows: the top darker along the sides where a solid block stands one higher next to it
                # (not when the block on top hides it: that covers the whole top)
                if y < 127 and codes[y + 1] not in CLEAR: continue
                sol = []
                for a, d in NEXT:
                    n = (lx + a, lz + d)
                    e = kept(n, y + 1) if 0 <= n[0] <= 511 and 0 <= n[1] <= 511 else 0
                    sol.append(1 if e and e not in CLEAR else 0)
                if any(sol):
                    cnt = (sol[0] + sol[4], sol[2] + sol[4], sol[0] + sol[3] + sol[6], sol[3] + sol[7], sol[1] + sol[7], sol[2] + sol[1] + sol[5])
                    for n, (pr, pc) in enumerate(((0, 1), (0, 2), (1, 0), (1, 1), (1, 2), (1, 3))):
                        if cnt[n]: darken(q + pr * IW + pc, AO[cnt[n]])
    return rgb, mask, tor


def iso_job(job):
    src, out, nether, k, rx, rz, seed, night = job
    if not os.path.exists(out):
        rgb, mask, tor = draw_iso(src, nether, k, rx, rz, seed, night)
        tmp = out + '.tmp'
        with open(tmp, 'wb') as f:
            for part in (mask, rgb, tor): f.write(zlib.compress(bytes(part), 1))
        os.replace(tmp, out)
    return out


def iso_load(path):
    data = open(path, 'rb').read(); parts = []
    for _ in range(3):
        d = zlib.decompressobj(); parts.append(d.decompress(data)); data = d.unused_data
    mask, rgb, tor = parts
    return rgb, mask, tor


NONZERO = bytes([0] + [1] * 255)                       # alpha -> 0/1, to find the drawn runs with bytes.find


def iso_compose(regs, cache_of, out_dir, torch_dir):
    """Paste the regions' pictures into 512 px tiles, back to front: solid pixels copied, see-through ones (alpha
    1..254, rgb premultiplied) blended over what the regions behind left there. Torches go into their own see-through
    tiles in torch_dir (only those with a torch), where anything a region nearer the viewer draws covers them; no
    torch_dir: none (the night layers share the day's). Returns the tiles written, the extent and the torch tiles."""
    tiles, ttiles = {}, {}
    bg = bg_of(os.path.dirname(os.path.normpath(out_dir)))   # out_dir is <layer>/0
    for rx, rz in sorted(regs, key=lambda r: (r[0] + r[1], r[0])):
        rgb, alpha, tor = iso_load(cache_of[(rx, rz)])
        X0 = (rx - rz) * 1024 - 1022; Y0 = (rx + rz) * 512 - 254
        for row in range(IH):
            r0 = row * IW
            m = alpha[r0:r0 + IW].translate(NONZERO)
            a = m.find(1)
            Y = Y0 + row; ty = Y // T; ly = Y - ty * T
            while a != -1:
                b = m.find(0, a)
                if b == -1: b = IW
                X = X0 + a; end = X0 + b
                while X < end:                         # split the run at tile edges
                    tx = X // T; stop = min(end, (tx + 1) * T)
                    buf = tiles.get((tx, ty))
                    if buf is None: buf = tiles[(tx, ty)] = bytearray(bg * (T * T))
                    i0 = r0 + (X - X0); n = stop - X
                    src = 3 * i0; dst = 3 * (ly * T + (X - tx * T))
                    if alpha.count(255, i0, i0 + n) == n:
                        buf[dst:dst + 3 * n] = rgb[src:src + 3 * n]
                    else:
                        for j in range(n):
                            al = alpha[i0 + j]; s = src + 3 * j; t = dst + 3 * j
                            if al == 255: buf[t:t + 3] = rgb[s:s + 3]
                            else:
                                f = 1 - al / 255
                                buf[t:t + 3] = bytes((min(255, int(rgb[s] + buf[t] * f)), min(255, int(rgb[s + 1] + buf[t + 1] * f)),
                                                      min(255, int(rgb[s + 2] + buf[t + 2] * f))))
                    tb = ttiles.get((tx, ty))
                    if tb is not None:                 # this region covers torches of the ones behind
                        o = ly * T + (X - tx * T); tb[o:o + n] = bytes(n)
                    X = stop
                a = m.find(1, b)
            tm = tor[r0:r0 + IW].translate(NONZERO)    # then its own torches on top
            a = tm.find(1)
            while a != -1:
                b = tm.find(0, a)
                if b == -1: b = IW
                for j in range(a, b):
                    X = X0 + j; tx = X // T
                    tb = ttiles.get((tx, ty))
                    if tb is None: tb = ttiles[(tx, ty)] = bytearray(T * T)
                    tb[ly * T + X - tx * T] = tor[r0 + j]
                a = tm.find(1, b)
    for (tx, ty), buf in tiles.items():
        png_write(os.path.join(out_dir, '%d_%d.png' % (tx, ty)), T, T, buf)
    torches = []
    if torch_dir: os.makedirs(torch_dir, exist_ok=True)
    for (tx, ty), tb in ttiles.items() if torch_dir else ():
        if tb.count(0) == T * T: continue              # every torch here was covered later
        rgba = bytearray(T * T * 4)
        nz = tb.translate(NONZERO); i = nz.find(1)
        while i != -1:
            rgba[4 * i:4 * i + 4] = bytes(TORCH[tb[i]]); i = nz.find(1, i + 1)
        png_write(os.path.join(torch_dir, '%d_%d.png' % (tx, ty)), T, T, rgba, alpha=True)
        torches.append('%d,%d' % (tx, ty))
    xs = [k[0] for k in tiles]; ys = [k[1] for k in tiles]
    return set(tiles), [min(xs) * T, min(ys) * T, (max(xs) + 1) * T, (max(ys) + 1) * T] if tiles else None, sorted(torches)


# ---------------------------------------------------------------- zooming out
def shrink(children, bg):
    """Four 512 px tiles (or None) as a 2x2 block -> one 512 px tile at half the scale."""
    out = bytearray(bg * (T * T)); h = T // 2
    for (qx, qz), px in children.items():
        if px is None: continue
        for y in range(h):
            r1 = (2 * y) * T * 3; r2 = r1 + T * 3; o = ((qz * h + y) * T + qx * h) * 3
            for x in range(h):
                a, b = r1 + 6 * x, r2 + 6 * x
                for k in range(3):
                    out[o + 3 * x + k] = (px[a + k] + px[a + 3 + k] + px[b + k] + px[b + 3 + k]) >> 2
    return out


def zoom_job(job):
    out, z, px, pz, kids = job
    data = {q: (png_read(os.path.join(out, str(z + 1), '%d_%d.png' % k)) if k else None) for q, k in kids.items()}
    png_write(os.path.join(out, str(z), '%d_%d.png' % (px, pz)), T, T, shrink(data, bg_of(out)))


def zoom_out(pool, out, tiles):
    """Zoom levels -1 .. MIN_ZOOM under out/<z>/ from the tiles at zoom 0."""
    for z in range(-1, MIN_ZOOM - 1, -1):
        os.makedirs(os.path.join(out, str(z)), exist_ok=True)
        parents = {(x >> 1, y >> 1) for x, y in tiles}
        jobs = []
        for px, pz in parents:
            kids = {}
            for qx in (0, 1):
                for qz in (0, 1):
                    k = (px * 2 + qx, pz * 2 + qz)
                    kids[(qx, qz)] = k if k in tiles else None
            jobs.append((out, z, px, pz, kids))
        for _ in pool.imap_unordered(zoom_job, jobs): pass
        tiles = parents


# ---------------------------------------------------------------- the world
def find_regions(world):
    """{'overworld': {(rx, rz): path}, 'nether': {...}}"""
    regs = {'overworld': {}, 'nether': {}}
    for name, sub in (('overworld', 'region'), ('nether', os.path.join('DIM-1', 'region'))):
        for p in glob.glob(os.path.join(world, sub, 'r.*.*.mcr')):
            # the numbers written plainly ("r.0.0", never "r.00.0" or "r.-0.0") and inside the world border: one file
            # per region, the same ones beta-map-draw takes
            m = re.search(r'(?:^|[/\\])r\.(-?(?:0|[1-9]\d{0,5}))\.(-?(?:0|[1-9]\d{0,5}))\.mcr$', p)
            if not m or '-0.' in '.' + m[1] + '.' + m[2] + '.' or max(abs(int(m[1])), abs(int(m[2]))) > 100000: continue
            if os.path.getsize(p) > 8192: regs[name][(int(m[1]), int(m[2]))] = p
    return regs


def level_info(world):
    """(spawn [x, z] or None, when the world was last saved as a UTC datetime: the later of level.dat's LastPlayed
    and the newest region file's time, since some servers never update LastPlayed; the seed or None)"""
    times = [os.path.getmtime(p) for r in find_regions(world).values() for p in r.values()]
    seed = None
    try:
        data = field(parse(gzip.decompress(open(os.path.join(world, 'level.dat'), 'rb').read())), 'Data')
        spawn = [field(data, 'SpawnX'), field(data, 'SpawnZ')]
        try: times.append(field(data, 'LastPlayed') / 1000)
        except Exception: pass
        try: seed = int(field(data, 'RandomSeed'))
        except Exception: pass
    except Exception:
        spawn = None
    return spawn, datetime.datetime.fromtimestamp(max(times), datetime.timezone.utc) if times else datetime.datetime.now(datetime.timezone.utc), seed


def player_names(world):
    """Everyone who has ever joined: the world keeps players/NAME.dat for each (Bedrock players through a proxy often
    have names starting with "."), once per name whatever the case, sorted. None without a players folder."""
    try: files = [f[:-4] for f in os.listdir(os.path.join(world, 'players')) if f.endswith('.dat')]
    except OSError: return None
    return sorted({n.lower(): n for n in files}.values(), key=str.lower)


def players_ever(world):
    """How many players have ever joined (see player_names). None without a players folder."""
    names = player_names(world)
    return None if names is None else len(names)


def sha(p):
    h = hashlib.sha1()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    return h.hexdigest()


def read_places(path):
    """"overworld|nether X Z Name" per line, # for comments."""
    out = []
    for l in open(path, encoding='utf-8'):
        p = l.strip().split(None, 3)
        if len(p) == 4 and not p[0].startswith('#') and p[0] in ('overworld', 'nether'):
            try: out.append({'world': p[0], 'x': int(p[1]), 'z': int(p[2]), 'name': p[3][:60]})
            except ValueError: print('places: skipped', l.strip())
    return out


def schedule(a):
    """--every/--at as map.json's "next": {"every": hours, "first": hours after midnight UTC of the first redraw of
    the day}, or None. --at is in this computer's own time (like cron), turned into UTC here, so a change of clocks
    for summer time is picked up by the next draw."""
    if a.every is None:
        if a.at: sys.exit('--at needs --every too')
        return None
    if a.every not in (1, 2, 3, 4, 6, 8, 12, 24):
        sys.exit('--every: give the hours between redraws, one that divides a day: 1, 2, 3, 4, 6, 8, 12 or 24')
    m = re.fullmatch(r'(\d{1,2}):(\d\d)', a.at or '0:00')
    if not m or int(m[1]) > 23 or int(m[2]) > 59: sys.exit('--at: give a time like 06:30')
    local = datetime.datetime.now().astimezone().replace(hour=int(m[1]), minute=int(m[2]), second=0, microsecond=0)
    utc = local.astimezone(datetime.timezone.utc)
    return {'every': a.every, 'first': round((utc.hour + utc.minute / 60) % a.every, 4)}


def build(a):
    next_draw = schedule(a)
    world, out = os.path.abspath(a.world), os.path.abspath(a.out)
    regs = find_regions(world)
    if not regs['overworld']:
        if glob.glob(os.path.join(world, 'region', '*.mca')):
            sys.exit('%s is an Anvil world (Minecraft 1.2 or newer); beta-map only reads Beta worlds (.mcr files).' % world)
        sys.exit('No Beta region files (region/r.X.Z.mcr) in %s. Point it at the world folder, the one with level.dat.' % world)
    spawn, when, seed = level_info(world)
    if a.spawn:
        try: spawn = [int(v) for v in a.spawn.split(',')]
        except ValueError: sys.exit('--spawn: give it as X,Z')
    day = when.strftime('%Y-%m-%d_%H%M%S')
    cache = os.path.abspath(a.cache or out.rstrip('/\\') + '-cache')
    tiles_root = os.path.join(out, 'tiles')
    os.makedirs(cache, exist_ok=True)
    print('%s: %d Overworld and %d Nether region(s), as of %s UTC'
          % (world, len(regs['overworld']), len(regs['nether']), when.strftime('%Y-%m-%d %H:%M')), flush=True)
    drawer = None if a.no_drawer else (a.drawer or fast_drawer(cache))
    if drawer:
        # the fast drawer (beta-map-draw.c): keeps the tiles in tiles/c between runs and redoes only what changed
        tiles_dir, tiles_url = os.path.join(tiles_root, 'c'), 'tiles/c'
        print('  drawing with %s' % drawer, flush=True)
        try:
            r = subprocess.run([drawer, world, os.path.join(cache, 'c'), tiles_dir, '--png-level', str(a.png_level)]
                               + (['--seed', str(seed)] if seed is not None else []) + (['--night'] if a.night else []))
        except OSError as e:                           # built for another machine, not executable, ...
            sys.exit("%s can't run here (%s). Build it again on this machine (see the README), or draw in Python "
                     "with --no-drawer." % (drawer, e.strerror or e))
        if r.returncode: sys.exit('%s failed (exit code %d); the site still has the last map' % (drawer, r.returncode))
        layers = json.load(open(os.path.join(cache, 'c', 'summary.json')))['layers']
    else:
        tiles_dir, tiles_url = os.path.join(tiles_root, day), 'tiles/' + day
        shutil.rmtree(tiles_dir, ignore_errors=True); os.makedirs(tiles_dir)
        layers = draw_python(a, world, regs, cache, tiles_dir, seed)
    write_site(a, out, world, day, when, spawn, next_draw, layers, tiles_root, tiles_dir, tiles_url)


def fast_drawer(cache):
    """The fast drawer, built from beta-map-draw.c when there's none yet or the source is newer (an update): next to
    this script, or in the cache if that folder can't be written. None (with a warning) if there's no C compiler or
    zlib: then the drawing is done in Python."""
    src = os.path.join(HERE, 'beta-map-draw.c')
    name = 'beta-map-draw.exe' if os.name == 'nt' else 'beta-map-draw'
    places = [os.path.join(HERE, name), os.path.join(cache, name)]
    built = [p for p in places if os.path.isfile(p)]
    if not os.path.isfile(src):
        return built[0] if built else None
    fresh = [p for p in built if os.path.getmtime(p) >= os.path.getmtime(src)]
    if fresh: return fresh[0]
    compilers = [c for c in (os.environ.get('CC'), 'cc', 'gcc', 'clang') if c and shutil.which(c)]
    why = 'no C compiler found (cc, gcc or clang)'
    if compilers:
        cc = compilers[0]
        print('  building the fast drawer (%s)...' % cc, flush=True)
        for out in places:                              # next to this script, or else in the cache
            try:
                os.makedirs(os.path.dirname(out), exist_ok=True)
                r = subprocess.run([cc, '-std=c99', '-O2', '-o', out, src, '-lz', '-lm'], capture_output=True, text=True)
            except OSError as e:
                why = str(e); break
            if r.returncode == 0 and os.path.isfile(out): return out
            err = r.stderr.strip()
            why = ('zlib is missing (Debian, Ubuntu, Raspberry Pi OS: sudo apt install zlib1g-dev)' if 'zlib.h' in err
                   else 'the build failed: ' + (err.splitlines() or ['?'])[-1][:200])
            if not re.search(r'Permission denied|Read-only file system', err): break   # (only a folder it can't write is worth another try)
    if built:
        print('  WARNING: the fast drawer could not be built again (%s); using the old one' % why, flush=True)
        return built[0]
    print('  WARNING: %s. Drawing in Python instead: this is much slower and needs much more memory. See "The drawer" in '
          'the README.' % why, flush=True)
    return None


def draw_python(a, world, regs, cache, day_dir, seed=None):
    """The drawing in Python (no beta-map-draw built): every run draws a new tiles folder. Returns the layers. seed:
    the world's, for the biome colours."""
    layers, keep = {}, set()
    pool = multiprocessing.Pool(a.jobs or max(1, (os.cpu_count() or 2) - 1))
    try:
        hashes = {w: {k: sha(p) for k, p in r.items()} for w, r in regs.items()}
        # top-down pictures and heights
        for layer, w, hlayer in (('flat', 'overworld', 'height'), ('nether', 'nether', 'nether-height')):
            rs = regs[w]
            if not rs: continue
            night = a.night and w == 'overworld'
            o = os.path.join(day_dir, layer); os.makedirs(os.path.join(o, '0'))
            ho = os.path.join(day_dir, hlayer, '0'); os.makedirs(ho)
            no = os.path.join(day_dir, 'flat-night')
            if night: os.makedirs(os.path.join(no, '0'))
            jobs = [(p, os.path.join(o, '0', '%d_%d.png' % k), os.path.join(ho, '%d_%d.png' % k),
                     os.path.join(no, '0', '%d_%d.png' % k) if night else None, w == 'nether', k[0], k[1], seed)
                    for k, p in rs.items()]
            for _ in pool.imap_unordered(flat_job, jobs): pass
            bounds = {'bounds': [min(r[0] for r in rs) * T, min(r[1] for r in rs) * T,
                                 (max(r[0] for r in rs) + 1) * T, (max(r[1] for r in rs) + 1) * T]}
            for name, d in ((layer, o),) + ((('flat-night', no),) if night else ()):
                zoom_out(pool, d, set(rs))
                layers[name] = bounds
            print('  %s: %d region(s)' % (layer, len(rs)), flush=True)
        # the isometric pictures: each region's picture per direction cached by its file's hash
        jobs = {}
        for base_name, w in (('iso', 'overworld'), ('nether-iso', 'nether')):
            rs = regs[w]
            if not rs: continue
            for k in range(8 if a.night and w == 'overworld' else 4):   # (4..7: the same at night)
                layer = '%s%d%s' % (base_name, k & 3, '-night' if k >= 4 else '')
                cache_of = {turn_region(*key, k & 3): os.path.join(cache, '%s-v%s-%s.bin' % (layer, VERSION, hashes[w][key])) for key in rs}
                todo = [(rs[key], cache_of[turn_region(*key, k & 3)], w == 'nether', k & 3, key[0], key[1], seed, k >= 4) for key in rs
                        if not os.path.exists(cache_of[turn_region(*key, k & 3)])]
                jobs[layer] = (cache_of, todo)
        alljobs = [j for _, todo in jobs.values() for j in todo]
        print('  drawing %d region picture(s) (%d from the cache)...' % (len(alljobs), sum(len(c) for c, _ in jobs.values()) - len(alljobs)), flush=True)
        for n, _ in enumerate(pool.imap_unordered(iso_job, alljobs), 1):
            if n % 10 == 0 or n == len(alljobs): print('    %d/%d' % (n, len(alljobs)), flush=True)
        for layer, (cache_of, todo) in jobs.items():
            o = os.path.join(day_dir, layer); os.makedirs(os.path.join(o, '0'))
            night = layer.endswith('-night')
            tiles, bounds, torches = iso_compose(set(cache_of), cache_of, os.path.join(o, '0'),
                                                 None if night else os.path.join(day_dir, layer + '-torches', '0'))
            zoom_out(pool, o, tiles)
            print('  %s: %d tiles, %d with torches' % (layer, len(tiles), len(torches)), flush=True)
            layers[layer] = {'bounds': bounds}
            if not night: layers[layer + '-torches'] = {'list': torches}   # zoom 0 only: too small to see further out
            keep |= set(cache_of.values())
        for f in glob.glob(os.path.join(cache, '*.bin')):  # the cache keeps only this world's current regions
            if f not in keep: os.remove(f)
    finally:
        pool.close(); pool.join()
    return layers


def write_site(a, out, world, day, when, spawn, next_draw, layers, tiles_root, tiles_dir, tiles_url):
    # map.json: what the page shows
    hcache = {}
    def height(w, x, z):                               # the top block's height there; None if unknown
        name = os.path.join(tiles_dir, 'height' if w == 'overworld' else 'nether-height', '0', '%d_%d.png' % (x >> 9, z >> 9))
        if name not in hcache: hcache[name] = png_read(name) if os.path.exists(name) else None
        hp = hcache[name]; i = 3 * ((z & 511) * T + (x & 511))
        return hp[i] if hp and hp[i + 1] else None
    places = read_places(a.places) if a.places else []
    for p in places: p['y'] = height(p['world'], p['x'], p['z'])
    info = {'id': day, 'title': a.title, 'taken': when.strftime('%Y-%m-%d %H:%M'), 'spawn': spawn,
            'spawnY': height('overworld', *spawn) if spawn else None, 'live': a.live,
            'players': None if a.no_player_count else players_ever(world), 'next': next_draw,
            # the names too, for the players list (only shown with live players): everyone from before livemap.lua
            'everyone': player_names(world) if a.live and not a.no_player_count else None,
            'tile': T, 'minZoom': MIN_ZOOM, 'layers': layers, 'places': places, 'tiles': tiles_url}
    for f in os.listdir(WEB):
        if f == 'index.html':                          # the title in the page itself too, for link previews (Discord...)
            import html
            page = open(os.path.join(WEB, f), encoding='utf-8').read()
            t = html.escape(a.title)
            page = page.replace('<title>Beta map</title>', '<title>%s</title>' % t, 1) \
                       .replace('<h1 id="name">Beta map</h1>', '<h1 id="name">%s</h1>' % t, 1)
            with open(os.path.join(out, f), 'w', encoding='utf-8', newline='\n') as o: o.write(page)
        else:
            shutil.copy(os.path.join(WEB, f), os.path.join(out, f))
    open(os.path.join(out, '.nojekyll'), 'w').close()  # GitHub Pages: serve the files as they are
    tmp = os.path.join(out, 'map.json.tmp')
    with open(tmp, 'w') as f: json.dump(info, f)
    os.replace(tmp, os.path.join(out, 'map.json'))
    for d in glob.glob(os.path.join(tiles_root, '*')):   # older maps go once the new one is in place
        if os.path.abspath(d) != os.path.abspath(tiles_dir): shutil.rmtree(d, ignore_errors=True)
    print('Done: open %s through a web server (see the README).' % os.path.join(out, 'index.html'))


def main():
    ap = argparse.ArgumentParser(description='Draw an isometric web map of a Minecraft Beta (McRegion) world.')
    ap.add_argument('world', help='the world folder (with level.dat and region/)')
    ap.add_argument('out', help='where the website goes (made if missing; its tiles folder is replaced)')
    ap.add_argument('--title', default='Minecraft Beta map', help='shown at the top left of the page')
    ap.add_argument('--places', help='a text file of named places: "overworld X Z Name" per line')
    ap.add_argument('--spawn', help='X,Z to mark as spawn and start at (default: the world\'s spawn point)')
    ap.add_argument('--live', help='URL of a players.json for live player dots (see the README)')
    ap.add_argument('--no-player-count', action='store_true', help='hide the "Visitors" counter (players who ever joined)')
    ap.add_argument('--night', action='store_true', help='draw the Overworld at night too, for the page\'s night switch '
                    '(about twice the drawing, and a larger site)')
    ap.add_argument('--every', type=int, metavar='HOURS',
                    help='how often you redraw the map (1, 2, 3, 4, 6, 8, 12 or 24): shows "Next update" on the page')
    ap.add_argument('--at', metavar='HH:MM', help='with --every: the time of one of the redraws, in this computer\'s '
                    'own time like cron (default 00:00)')
    ap.add_argument('--cache', help='where finished region pictures are kept between runs (default: OUT-cache)')
    ap.add_argument('--jobs', type=int, help='how many processes draw at once (default: CPU cores - 1)')
    ap.add_argument('--drawer', help='use this drawer (default: beta-map-draw, built from beta-map-draw.c when needed)')
    ap.add_argument('--no-drawer', action='store_true', help='draw in Python even if beta-map-draw is built')
    ap.add_argument('--png-level', type=int, default=1, metavar='0-9',
                    help='with beta-map-draw: PNG compression, 1 (fast, the default) to 9 (smallest files)')
    a = ap.parse_args()
    # Draw at the lowest CPU priority (the drawer and worker processes inherit it): on a small computer that also
    # runs the game server, the server comes first and the map is drawn in the spare time. Costs nothing when idle.
    try: os.nice(19)
    except (AttributeError, OSError): pass      # (Windows has no nice)
    build(a)


if __name__ == '__main__':
    main()
