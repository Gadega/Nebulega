#!/usr/bin/env python3
"""The Decomp Room: a test gallery of the objects whose drawing we have fought with (water, bubbles, crystals, the
sun's glare, the Honeyhive waterfall), set out on the west lawn of the Peach's Castle garden.

It writes host/decomp_room.h: replacement tables for /StageData/PeachCastleGardenGalaxy (layer A objects, the start
points, rail 0) that host.c serves in place of the store's own while the debug menu's "Decomp Room" warp is on. The
garden's story (PrologueDirector, the movie, the meteor attack and its switches, the Koopa ships, Peach) is left out,
everything else of the garden stays (the lake, the castle and its windows, the sky, the crystals, the fountains).

Every object's row is copied from a stage of the game that places it (its arguments as the game has them), with the
switches, groups and view groups cleared and the place moved; heights come from the garden's own collision.

  python3 tools/decomp_room.py [game.pak]     (default ~/smg-ps3/content-be/game.pak, the big-endian store)
"""
import math
import os
import re
import struct
import sys
import zlib

PAK = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/smg-ps3/content-be/game.pak")
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "host", "decomp_room.h")
GALAXY = "/StageData/PeachCastleGardenGalaxy"

# ---- the store ------------------------------------------------------------------------------------------------
f = open(PAK, "rb")
head = f.read(64)
assert head[:8] == b"NBSTORE\0", "not a store"
version, count = struct.unpack(">II", head[8:16])
nodes_at, hashes_at, names_at, _ = struct.unpack(">QQQQ", head[16:48])
size = os.path.getsize(PAK)
index_at = min(nodes_at, hashes_at, names_at)
f.seek(index_at)
index = f.read(size - index_at)
NODES = [struct.unpack(">QQIIIIII", index[nodes_at - index_at + 40 * i:nodes_at - index_at + 40 * i + 40]) for i in range(count)]


def node_name(i):
    o = names_at - index_at + NODES[i][2]
    return index[o:index.index(b"\0", o)].decode()


def node_path(i):
    parts = []
    while True:
        parts.append(node_name(i))
        parent = NODES[i][3]
        if parent == i or parent == 0xFFFFFFFF:
            break
        i = parent
    return "/".join(reversed(parts))


PATHS = {node_path(i).lower(): i for i in range(count)}


def read(path):
    i = PATHS[path.lower()]
    f.seek(NODES[i][0])
    return f.read(NODES[i][1])


def exists(path):
    return path.lower() in PATHS


# ---- tables (NTBL, the importer's cook/table.rs, here big-endian) ---------------------------------------------
def col_hash(name):
    h = 0
    for c in name.encode():
        h = (h * 31 + c) & 0xFFFFFFFF
    return h


KIND_INT, KIND_FIELD, KIND_FLOAT, KIND_TEXT = 0, 1, 2, 3


class Table:
    def __init__(self, data):
        assert data[:4] == b"NTBL", "not a table"
        rows, cols, rows_at, text_at, text_size = struct.unpack(">IIIII", data[4:24])
        self.cols = [struct.unpack(">IIBB", data[32 + 12 * c:42 + 12 * c]) for c in range(cols)]  # hash, mask, kind, width
        self.rows = []
        for r in range(rows):
            cells = {}
            for c, (h, mask, kind, width) in enumerate(self.cols):
                word, = struct.unpack(">I", data[rows_at + 4 * (r * cols + c):rows_at + 4 * (r * cols + c) + 4])
                if kind == KIND_TEXT:
                    e = data.index(b"\0", text_at + word)
                    cells[h] = data[text_at + word:e]
                else:
                    cells[h] = word
            self.rows.append(cells)

    def col(self, name):
        h = col_hash(name)
        for c in self.cols:
            if c[0] == h:
                return c
        return None

    def get(self, row, name):
        c = self.col(name)
        v = row[c[0]]
        if c[2] == KIND_FLOAT:
            return struct.unpack(">f", struct.pack(">I", v))[0]
        if c[2] == KIND_TEXT:
            return v.decode("utf-8", "replace")
        if c[2] == KIND_INT:
            bits = c[3]
            v &= (1 << bits) - 1
            return v - (1 << bits) if v >> (bits - 1) else v
        return v

    def set(self, row, name, value):
        c = self.col(name)
        if c is None:
            return
        h, mask, kind, width = c
        if kind == KIND_FLOAT:
            row[h] = struct.unpack(">I", struct.pack(">f", float(value)))[0]
        elif kind == KIND_TEXT:
            row[h] = value.encode() if isinstance(value, str) else value
        else:
            row[h] = int(value) & mask

    def blank(self):
        """A row of the table's columns with nothing set: no switch, group or rail (all ones), floats 0, text ""."""
        row = {}
        for h, mask, kind, width in self.cols:
            row[h] = b"" if kind == KIND_TEXT else 0 if kind == KIND_FLOAT else mask
        return row

    def adopt(self, other, row):
        """A row of `other` (another stage's table) in this table's columns: the cells both have, the rest blank."""
        out = self.blank()
        mine = {c[0]: c for c in self.cols}
        theirs = {c[0]: c for c in other.cols}
        for h, v in row.items():
            if h in mine and mine[h][2] == theirs[h][2]:
                out[h] = v & mine[h][1] if mine[h][2] in (KIND_INT, KIND_FIELD) else v
        return out

    def bytes(self):
        text = bytearray(b"\0")
        offsets = {b"": 0}
        cols = len(self.cols)
        body = bytearray()
        for row in self.rows:
            for h, mask, kind, width in self.cols:
                v = row[h]
                if kind == KIND_TEXT:
                    if v not in offsets:
                        offsets[v] = len(text)
                        text += v + b"\0"
                    v = offsets[v]
                body += struct.pack(">I", v)
        rows_at = 32 + 12 * cols
        text_at = rows_at + len(body)
        out = bytearray(b"NTBL" + struct.pack(">IIIII", len(self.rows), cols, rows_at, text_at, len(text)) + bytes(8))
        for h, mask, kind, width in self.cols:
            out += struct.pack(">IIBBH", h, mask, kind, width, 0)
        out += body + text
        while len(out) % 32:
            out += b"\0"
        return bytes(out)


def table(path):
    return Table(read(path))


# ---- the garden's ground (its collision, NCOL: the importer's cook/kcl.rs) -------------------------------------
def collision(path, offset=(0.0, 0.0, 0.0), scale=1.0):
    d = read(path)
    pa, pn, na, nn, ra, rn = struct.unpack(">6I", d[4:28])
    P = [struct.unpack(">fff", d[pa + 12 * i:pa + 12 * i + 12]) for i in range(pn)]
    N = [struct.unpack(">fff", d[na + 12 * i:na + 12 * i + 12]) for i in range(nn)]

    def cross(a, b):
        return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])

    def dot(a, b):
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]

    tris = []
    for k in range(1, rn):
        h, pi, fi, e1, e2, e3, _ = struct.unpack(">f6I", d[ra + 28 * k:ra + 28 * k + 28])
        A, fn, n1, n2, n3 = P[pi], N[fi], N[e1], N[e2], N[e3]
        c1, c2 = cross(n1, fn), cross(n2, fn)
        try:
            B = tuple(A[j] + c2[j] * (h / dot(c2, n3)) for j in range(3))
            C = tuple(A[j] + c1[j] * (h / dot(c1, n3)) for j in range(3))
        except ZeroDivisionError:
            continue
        move = lambda v: tuple(v[j] * scale + offset[j] for j in range(3))
        tris.append((move(A), move(B), move(C), fn))
    return tris


GROUND = collision("/ObjectData/PeachCastleGardenPlanet/peachcastlegardenplanet.kcl") + \
    collision("/ObjectData/PeachCastleTownBeforeAttack/peachcastletownbeforeattack.kcl")


def floor(x, z, top=6000.0):
    """The highest floor (a face looking up) under (x, top, z)."""
    best = None
    for A, B, C, n in GROUND:
        if n[1] < 0.5 or min(A[0], B[0], C[0]) > x or max(A[0], B[0], C[0]) < x or \
                min(A[2], B[2], C[2]) > z or max(A[2], B[2], C[2]) < z:
            continue
        d = (B[2] - C[2]) * (A[0] - C[0]) + (C[0] - B[0]) * (A[2] - C[2])
        if abs(d) < 1e-9:
            continue
        l1 = ((B[2] - C[2]) * (x - C[0]) + (C[0] - B[0]) * (z - C[2])) / d
        l2 = ((C[2] - A[2]) * (x - C[0]) + (A[0] - C[0]) * (z - C[2])) / d
        l3 = 1 - l1 - l2
        if min(l1, l2, l3) < -1e-4:
            continue
        y = l1 * A[1] + l2 * B[1] + l3 * C[1]
        if y <= top and (best is None or y > best):
            best = y
    if best is None:
        raise SystemExit("no ground at %.0f, %.0f" % (x, z))
    return best


# ---- where each object comes from -----------------------------------------------------------------------------
def source_row(name, stage=None):
    """The first row placing `name` in the game (in `stage` if given): (its table, the row)."""
    for path in sorted(PATHS):
        m = re.match(r"/stagedata/([^/]+)/jmp/(placement|mapparts)/[^/]+/(objinfo|planetobjinfo|mappartsinfo)$", path)
        if not m or (stage and m.group(1) != stage.lower()):
            continue
        t = Table(read(path))
        if t.col("name") is None:
            continue
        for row in t.rows:
            if t.get(row, "name") == name:
                return t, row
    raise SystemExit("no stage places %s" % name)


# ---- the room -------------------------------------------------------------------------------------------------
# The west lawn (x -14000..-11750, z -6250..-2750, floor 390-480). Mario starts at its north end looking south (-z).
START = (-12875.0, -2350.0)
LEFT, RIGHT = -13550.0, -12200.0
ROWS = [-3700.0, -4500.0, -5300.0, -6100.0]

# name, stage it is copied from (None: the first), x, z, height above the floor, scale, y rotation, args (index: value),
# what it is for us. Arguments not given stay as that stage has them.
EXHIBITS = [
    ("BigBubbleGenerator", "cubebubbleexazone", LEFT, ROWS[0], 350.0, None, 0.0, {}, "Bubble Breeze bubble (opaque rainbow / white bubble)"),
    ("CrystalCageM", None, LEFT, ROWS[1], 0.0, None, 0.0, {0: -1, 1: -1, 2: -1, 3: -1, 7: -1}, "crystal, medium (screen-copy refraction, blocky)"),
    ("AirBubbleGenerator", None, LEFT, ROWS[2], 0.0, None, 0.0, {}, "air bubbles (bubble material)"),
    ("ItemBubble", None, LEFT, ROWS[3], 250.0, None, 0.0, {}, "item bubble (bubble material)"),
    ("FountainBig", "peachcastlegardengalaxy", RIGHT, ROWS[0], 0.0, None, 0.0, {}, "fountain water (as in the garden plaza)"),
    ("WhirlPoolAccelerator", None, RIGHT, ROWS[1], 0.0, (1.5, 3.0, 1.5), 0.0, {}, "whirlpool (whirlpool water material)"),
    ("OceanSphere", None, RIGHT, ROWS[2], 550.0, (3.0, 3.0, 3.0), 0.0, {}, "water sphere, radius 300 (ocean water, screen reads)"),
    ("OceanBowl", None, RIGHT, ROWS[3], 420.0, (4.0, 4.0, 4.0), 0.0, {}, "water bowl, radius 400 (ocean_bowl material)"),
]

# Honeyhive (ForestHomePlanet with its Indirect waterfall/river layer) as a floating diorama past the lawn's west edge.
DIORAMA_SCALE = 0.35
DIORAMA = (-18200.0, None, -4600.0)  # y: the waterfall's foot (local y -2620) level with the lawn
# The sun with its GlareLine. BrightSun ignores its place: each frame it stands a fixed distance from the camera along
# its rotation (BrightObj.cpp BrightSun::control). An x rotation alone (no order question): -165 turns +z to due south
# (-z), 15 degrees up; due south from the lawn is clear of the castle (south-east).
SUN_ROT_X = -165.0
# The Loopdeeswoop water (OceanRing, arg 0 = 2 as in SurfingLv1) on a closed oval rail over the corridor south of the lawn.
RING_CENTRE, RING_RADII, RING_HEIGHT, RING_POINTS, RING_WIDTH = (-12750.0, -7700.0), (900.0, 1100.0), 800.0, 8, 12

garden_objs = table(GALAXY + "/jmp/placement/layera/objinfo")
STORY = {"PrologueDirector", "MovieStarter", "MeteorCannon", "KoopaShipE", "TimerSwitch", "SwitchSynchronizerReverse", "Peach"}
kept = [row for row in garden_objs.rows if garden_objs.get(row, "name") not in STORY]
dropped = len(garden_objs.rows) - len(kept)
kept_count = len(kept)
garden_objs.rows = kept

legend = []
next_id = 3000


def place(t, row, x, y, z, rot_y=0.0, scale=None, args=None):
    global next_id
    t.set(row, "pos_x", x)
    t.set(row, "pos_y", y)
    t.set(row, "pos_z", z)
    t.set(row, "dir_x", 0.0)
    t.set(row, "dir_y", rot_y)
    t.set(row, "dir_z", 0.0)
    if scale is not None:
        for k, s in zip("xyz", scale):
            t.set(row, "scale_" + k, s)
    for name in ("SW_APPEAR", "SW_DEAD", "SW_A", "SW_B", "SW_SLEEP", "SW_AWAKE", "SW_PARAM", "CastId", "ViewGroupId",
                 "MessageId", "ClippingGroupId", "GroupId", "DemoGroupId", "MapParts_ID", "Obj_ID", "ParentID",
                 "CommonPath_ID", "FollowId", "GeneratorID"):
        t.set(row, name, -1)
    for k, v in (args or {}).items():
        t.set(row, "Obj_arg%d" % k, v)
    t.set(row, "l_id", next_id)
    next_id += 1
    return row


for name, stage, x, z, above, scale, rot, args, what in EXHIBITS:
    src_t, src = source_row(name, stage)
    row = garden_objs.adopt(src_t, src)
    y = floor(x, z) + above
    place(garden_objs, row, x, y, z, rot, scale, args)
    garden_objs.rows.append(row)
    legend.append("%-20s at (%6.0f, %5.0f, %6.0f): %s" % (name, x, y, z, what))

# Honeyhive diorama
src_t, src = source_row("ForestHomePlanet", "foresthomezone")
row = garden_objs.adopt(src_t, src)
lawn_edge = floor(-13900.0, DIORAMA[2])
dy = lawn_edge + 2620.0 * DIORAMA_SCALE
place(garden_objs, row, DIORAMA[0], dy, DIORAMA[2], 0.0, (DIORAMA_SCALE,) * 3)
garden_objs.rows.append(row)
legend.append("%-20s at (%6.0f, %5.0f, %6.0f): Honeyhive planet at %.2f scale, its waterfall + river (Indirect layer) "
              "(local +x, so likely the side facing the lawn); best seen from the lawn's west edge" % ("ForestHomePlanet", DIORAMA[0], dy, DIORAMA[2], DIORAMA_SCALE))

# the sun
src_t, src = source_row("BrightSun", "eggstargalaxy")
row = garden_objs.adopt(src_t, src)
place(garden_objs, row, START[0], floor(*START), START[1], 0.0, None)
garden_objs.set(row, "dir_x", SUN_ROT_X)
garden_objs.rows.append(row)
legend.append("%-20s due south, %.0f degrees up (it follows the camera): the sun and its GlareLine (the giant '*' bug)"
              % ("BrightSun", 180.0 + SUN_ROT_X if SUN_ROT_X > -180 else 0))

# the water ring on rail 0 (row 0 of CommonPathInfo, l_id 1: a meteor cannon's, unused here)
paths = table(GALAXY + "/jmp/path/commonpathinfo")
path_row = paths.rows[0]
assert paths.get(path_row, "l_id") == 1, "rail 0 is not l_id 1 any more"
points = table(GALAXY + "/jmp/path/commonpathpointinfo.0")
template = points.rows[0]
points.rows = []
cx, cz = RING_CENTRE
ring_floor = max(floor(cx + RING_RADII[0] * math.cos(a), cz + RING_RADII[1] * math.sin(a))
                 for a in [i * 2 * math.pi / 16 for i in range(16)])
ring_y = ring_floor + RING_HEIGHT
handle = 0.55 * 2 * math.pi / RING_POINTS  # Bezier handles along the tangent: a near-circle
for i in range(RING_POINTS):
    a = i * 2 * math.pi / RING_POINTS
    px, pz = cx + RING_RADII[0] * math.cos(a), cz + RING_RADII[1] * math.sin(a)
    tx, tz = -RING_RADII[0] * math.sin(a), RING_RADII[1] * math.cos(a)
    p = dict(template)
    for k, v in (("pnt0_x", px), ("pnt0_y", ring_y), ("pnt0_z", pz),
                 ("pnt1_x", px - tx * handle / 2), ("pnt1_y", ring_y), ("pnt1_z", pz - tz * handle / 2),
                 ("pnt2_x", px + tx * handle / 2), ("pnt2_y", ring_y), ("pnt2_z", pz + tz * handle / 2),
                 ("point_arg0", 0), ("point_arg1", RING_WIDTH), ("id", i)):
        points.set(p, k, v)
    points.rows.append(p)
paths.set(path_row, "closed", "CLOSE")
paths.set(path_row, "num", RING_POINTS)
if paths.col("num") is None:  # the column's name is not "num" in every release: the one after "closed"
    order = [c[0] for c in paths.cols]
    h = order[order.index(col_hash("closed")) + 1]
    path_row[h] = RING_POINTS
src_t, src = source_row("OceanRing", "surfinglv1zone")
row = garden_objs.adopt(src_t, src)
place(garden_objs, row, cx, ring_y, cz, 0.0, None, {0: 2})
garden_objs.set(row, "CommonPath_ID", 1)
garden_objs.rows.append(row)
legend.append("%-20s at (%6.0f, %5.0f, %6.0f): Loopdeeswoop water (shape 2) on a closed oval rail, %.0f x %.0f, "
              "over the corridor south of the lawn" % ("OceanRing", cx, ring_y, cz, 2 * RING_RADII[0], 2 * RING_RADII[1]))

# what was in the garden already
legend.append("already in the garden: CrystalCageS (one at the lawn's north end, more along it), the lake, the castle "
              "(windows) to the south-east, GalaxySky, FountainBig x4 in the plaza")

# Mario: both start points on the lawn, standing (arg 0 = 1), the stage's default camera
starts = table(GALAXY + "/jmp/start/layera/startinfo")
sy = floor(*START)
for row in starts.rows:
    starts.set(row, "pos_x", START[0])
    starts.set(row, "pos_y", sy)
    starts.set(row, "pos_z", START[1])
    starts.set(row, "dir_y", 180.0)
    starts.set(row, "Obj_arg0", 1)
    starts.set(row, "Camera_id", -1)

files = [
    ("jmp/placement/layera/objinfo", garden_objs.bytes()),
    ("jmp/start/layera/startinfo", starts.bytes()),
    ("jmp/path/commonpathinfo", paths.bytes()),
    ("jmp/path/commonpathpointinfo.0", points.bytes()),
]
# Check: the tables read back as written.
for rel, data in files:
    Table(data)

# The store's own files these replace, by size and CRC: the host serves the room only over the same store.
originals = [(rel, len(read(GALAXY + "/" + rel)), zlib.crc32(read(GALAXY + "/" + rel))) for rel, _ in files]

with open(OUT, "w") as o:
    o.write("/* Generated by tools/decomp_room.py from the store (version %u): do not edit. The Decomp Room's tables for\n"
            "   %s (host.c room_*). */\n" % (version, GALAXY))
    o.write("#define ROOM_FOLDER \"%s\"\n#define ROOM_FILES %d\n#define ROOM_LEGEND %d\n" % (GALAXY, len(files), len(legend)))
    for n, (rel, data) in enumerate(files):
        o.write("static const unsigned char kRoomData%d[%d] __attribute__((aligned(32))) = {\n" % (n, len(data)))
        for k in range(0, len(data), 24):
            o.write("    " + ",".join("0x%02x" % b for b in data[k:k + 24]) + ",\n")
        o.write("};\n")
    o.write("static const struct { const char* path; const unsigned char* data; unsigned size; unsigned was_size, was_crc; } kRoomFiles[ROOM_FILES] = {\n")
    for n, ((rel, data), (_, was_size, was_crc)) in enumerate(zip(files, originals)):
        o.write("    {\"%s\", kRoomData%d, %d, %d, 0x%08xu},\n" % (rel, n, len(data), was_size, was_crc))
    o.write("};\nstatic const char* const kRoomLegend[ROOM_LEGEND] = {\n")
    for line in legend:
        o.write("    \"%s\",\n" % line.replace("\\", "\\\\").replace("\"", "\\\""))
    o.write("};\n")

print("wrote %s: %d garden objects kept (%d story objects left out), %d added; start at (%.0f, %.0f, %.0f)"
      % (OUT, kept_count, dropped, len(garden_objs.rows) - kept_count, START[0], sy, START[1]))
for line in legend:
    print("  " + line)
