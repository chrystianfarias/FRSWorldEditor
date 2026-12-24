#!/usr/bin/env python3
"""Makes a small stand-in for a Need for Speed Underground 2 folder, and Assetto
Corsa tracks to bring into it, for FRSWorldEditor.exe --track-selftest. Nothing
of either game is in it: the files are written from docs/NFSU2-FORMATS.md.

    python3 make_test_game.py <output folder> [--big]

Leaves <output>/game (TRACKS/L4RA.BUN, STREAML4RA.BUN) and <output>/tracks.
"""
import math, os, random, struct, sys

import numpy as np

def h(name):
    v = 0xFFFFFFFF
    for c in name.encode(): v = (v * 33 + c) & 0xFFFFFFFF
    return v

def chunk(i, data): return struct.pack('<II', i, len(data)) + data

class Section:
    """Chunks laid out by where they land: the section starts on 2 KiB."""
    def __init__(self): self.b = bytearray()
    def leaf(self, i, data, align):
        at = len(self.b) + 8
        fill = -at % align
        self.b += struct.pack('<II', i, fill + len(data)) + b'\x11' * fill + data
    def begin(self, i): self.b += struct.pack('<II', i, 0); return len(self.b)
    def end(self, at): struct.pack_into('<I', self.b, at - 4, len(self.b) - at)
    def pad(self, m=128):
        gap = -len(self.b) % m
        if 0 < gap < 8: gap += m
        if gap: self.b += struct.pack('<II', 0, gap - 8) + b'\0' * (gap - 8)

def dxt1(w, hh, colour):
    r, g, b = colour
    c = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
    return struct.pack('<HHI', c, max(c - 0x0841, 0), 0x1B1B1B1B) * (max(1, w // 4) * max(1, hh // 4))

def texture_pack(s, textures):
    s.pad()
    pack = s.begin(0xB3300000)
    info = s.begin(0xB3310000)
    s.b += chunk(0x33310001, struct.pack('<III', 0, 0, 0) + b'TEST'.ljust(28, b'\0') + b'\0' * 84)
    textures = sorted(textures, key=lambda t: h(t[0]))
    s.b += chunk(0x33310002, b''.join(struct.pack('<II', h(t[0]), 0) for t in textures))
    headers, formats, pixels = b'', b'', b''
    for name, fourcc, data, w, hh, use, blend in textures:
        e = bytearray(124)
        e[0x0C:0x0C + len(name)] = name.encode()
        struct.pack_into('<I', e, 0x24, h(name)); struct.pack_into('<I', e, 0x28, 0x1234)
        struct.pack_into('<IIII', e, 0x30, len(pixels), 0, len(data), 0)
        struct.pack_into('<IHH', e, 0x40, len(data), w, hh)
        e[0x48] = int(math.log2(w)); e[0x49] = int(math.log2(hh)); e[0x4E] = 1; e[0x55] = use; e[0x56] = blend
        headers += e
        f = bytearray(32); f[0x14:0x18] = fourcc; formats += f
        pixels += data
    s.b += chunk(0x33310004, headers) + chunk(0x33310005, formats)
    s.end(info)
    s.b += struct.pack('<II', 0, 0)
    data = s.begin(0xB3320000)
    s.b += chunk(0x33320001, b'\0' * 24)
    s.leaf(0x33320002, pixels, 128)
    s.end(data)
    s.end(pack)

def box(cx, cy, cz, sx, sy, sz):
    v, i = [], []
    for z in (0, 1):
        for x, y in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
            v.append((cx + x * sx / 2, cy + y * sy / 2, cz + z * sz, 0xFF808080, x * .5 + .5, y * .5 + .5))
    for a, b, c, d in ((0, 1, 5, 4), (1, 2, 6, 5), (2, 3, 7, 6), (3, 0, 4, 7), (4, 5, 6, 7), (3, 2, 1, 0)):
        i += [a, b, c, a, c, d]
    return v, i

def solid_list(s, objects):
    s.pad()
    pack = s.begin(0x80134000)
    head = s.begin(0x80134001)
    info = bytearray(0x90); struct.pack_into('<I', info, 0x0C, len(objects)); info[0x10:0x14] = b'TEST'
    s.b += chunk(0x134002, bytes(info))
    s.leaf(0x134003, b''.join(struct.pack('<II', x, 0) for x in sorted(h(o[0]) for o in objects)), 16)
    s.end(head)
    for name, verts, idx, texture in objects:
        s.pad()
        obj = s.begin(0x80134010)
        lo = [min(v[k] for v in verts) for k in range(3)]; hi = [max(v[k] for v in verts) for k in range(3)]
        d = bytearray(0xA4 + 32)
        struct.pack_into('<III', d, 0x0C, 0x16, h(name), len(idx) // 3); d[0x19] = 1
        struct.pack_into('<3f', d, 0x20, *lo); struct.pack_into('<3f', d, 0x30, *hi)
        struct.pack_into('<16f', d, 0x40, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)
        d[0xA4:0xA4 + len(name)] = name.encode()
        s.leaf(0x134011, bytes(d), 16)
        s.leaf(0x134012, struct.pack('<II', h(texture), 0), 8)
        s.b += chunk(0x134013, struct.pack('<II', 0x99, 0))
        mesh = s.begin(0x80134100)
        d = bytearray(0x40); struct.pack_into('<I', d, 0x10, 1); struct.pack_into('<I', d, 0x24, len(idx) // 3); struct.pack_into('<I', d, 0x34, len(verts))
        s.leaf(0x134900, bytes(d), 16)
        m = bytearray(60); struct.pack_into('<3f', m, 0, *lo); struct.pack_into('<I', m, 12, len(idx)); struct.pack_into('<3f', m, 16, *hi); struct.pack_into('<II', m, 0x1C, 0, 0xFF)
        s.leaf(0x134B02, bytes(m), 16)
        s.leaf(0x134B01, b''.join(struct.pack('<3fI2f', *v) for v in verts), 128)
        s.leaf(0x134B03, struct.pack('<%dH' % len(idx), *idx), 16)
        s.end(mesh)
        s.end(obj)
    s.end(pack)

def scenery(s, number, placed):
    s.pad()
    pack = s.begin(0x80034100)
    head = bytearray(60); struct.pack_into('<I', head, 0x0C, number)
    s.b += chunk(0x34101, bytes(head))
    names = sorted({p[0] for p in placed})
    infos, records, boxes = b'', b'', []
    for n in names:
        e = bytearray(68); e[:len(n)] = n.encode(); struct.pack_into('<II', e, 0x20, h(n), h(n)); struct.pack_into('<HH', e, 0x2C, 12, 12); struct.pack_into('<f', e, 0x3C, 10)
        infos += e
    for n, x, y, z, r in placed:
        e = bytearray(64)
        b = (x - r, y - r, z, x + r, y + r, z + 2 * r); boxes.append(b)
        struct.pack_into('<6f', e, 0, *b); struct.pack_into('<HH', e, 0x18, names.index(n), 0); struct.pack_into('<I', e, 0x1C, 1)
        struct.pack_into('<3f', e, 0x20, x, y, z); struct.pack_into('<9h', e, 0x2C, 8192, 0, 0, 0, 8192, 0, 0, 0, 8192)
        records += e
    s.b += chunk(0x34102, infos)
    s.leaf(0x34103, records, 16)
    # A flat tree: a root over nodes of five.
    nodes = [[i for i in range(k, min(k + 5, len(placed)))] for k in range(0, len(placed), 5)]
    assert len(nodes) <= 5
    whole = lambda ids: tuple(min(boxes[i][k] for i in ids) for k in range(3)) + tuple(max(boxes[i][k] for i in ids) for k in range(3, 6))
    tree = b''
    def node(b, kids): return struct.pack('<6fH5H', *b, len(kids), *(kids + [0] * (5 - len(kids))))
    if len(nodes) == 1: tree = node(whole(nodes[0]), nodes[0])
    else:
        tree = node(whole(range(len(placed))), [0x10000 - (k + 1) for k in range(len(nodes))]) + b''.join(node(whole(n), n) for n in nodes)
    s.b += chunk(0x34104, tree) + chunk(0x34105, b'\0' * 4) + chunk(0x34106, b'\0' * 128)
    s.end(pack)

def collision(s, number, x0, y0, x1, y1, z):
    s.pad()
    pack = s.begin(0x80034130)
    W, H = int(x1 // 32 - x0 // 32) + 1, int(y1 // 32 - y0 // 32) + 1
    s.leaf(0x34131, struct.pack('<IHH2f3ff3ff', number, W, H, x0 // 32 * 32, y0 // 32 * 32, x0, y0, z, 0, x1, y1, z, 0), 16)
    xs, ys = [int(v * 8) for v in (x0, x1, x1, x0)], [int(v * 8) for v in (y0, y0, y1, y1)]
    s.leaf(0x34134, struct.pack('<4BhH4h4h4h', 0, 0, 1, 0x11, int(math.floor(z)), 0xFFFF, *xs, *ys, *[int((z - math.floor(z)) * 256)] * 4), 16)
    s.leaf(0x34136, struct.pack('<HH', 0, 0xFFFF) * (W * H), 16)
    s.leaf(0x34137, b''.join(struct.pack('<HH', k, 1) for k in range(W * H)), 16)
    s.end(pack)

def game(folder):
    os.makedirs(folder + '/TRACKS', exist_ok=True)
    stream, entries, outlines, lists, ids = bytearray(), [], [], [], []
    def add(name, number, s, order, x=0., y=0., r=0.):
        s.b += b'\0' * (-len(s.b) % 16)
        stream.extend(b'\0' * (-len(stream) % 2048))
        e = bytearray(80); e[:len(name)] = name.encode()
        struct.pack_into('<II', e, 8, number, 0); struct.pack_into('<I', e, 0x10, 1); struct.pack_into('<IIII', e, 0x14, len(stream), len(s.b), len(s.b), order)
        struct.pack_into('<3fI', e, 0x24, x, y, r, 0xABCD0000 + number)
        entries.append(bytes(e)); stream.extend(s.b)
    alpha = struct.pack('<8sHHI', b'\xff\x00' + b'\x49\x92\x24\x49\x92\x24', 0x2400, 0x1200, 0x55555555) * 64
    wall = ('TEST_WALL', b'DXT1', dxt1(64, 64, (150, 120, 100)), 64, 64, 0, 0)
    road = ('TEST_ROAD', b'DXT1', dxt1(64, 64, (90, 90, 95)), 64, 64, 0, 0)
    tree = ('TEST_TREE', b'DXT5', alpha, 32, 32, 1, 1)
    for name, number, order in (('X0', 2400, 10), ('Y0', 2500, 30), ('Z0', 2600, 20)):
        s = Section(); texture_pack(s, [wall, road]); v, i = box(0, 0, 0, 2, 2, 2); solid_list(s, [('LIB_' + name, v, i, 'TEST_WALL')])
        add(name, number, s, order)
    # A city of 5 x 4 blocks of 240 m: a street zone each, not all square.
    k = 0
    size = 240.
    for gy in range(4):
        for gx in range(5):
            letter, n = 1 + k // 8, 1 + k % 8
            k += 1
            zone, number = letter * 100 + n, letter * 100 + n + 20
            x0, y0 = (gx - 2.5) * size, (gy - 2) * size
            name = chr(64 + letter) + str(n + 20)
            s = Section()
            if k % 3: texture_pack(s, [wall, road, tree])
            g = [(-size / 2, -size / 2, 0, 0xFF707070, 0, 0), (size / 2, -size / 2, 0, 0xFF707070, 20, 0), (size / 2, size / 2, 0, 0xFF707070, 20, 20), (-size / 2, size / 2, 0, 0xFF707070, 0, 20)]
            objs = [('TRN_' + name + '_GROUND', g, [0, 1, 2, 0, 2, 3], 'TEST_ROAD')]
            v, i = box(0, 0, 0, 30, 30, 40 + 10 * (k % 4)); objs.append(('XB_%s_TOWER_1A_00' % name, v, i, 'TEST_WALL'))
            v, i = box(0, 0, 0, 1, 1, 6); objs.append(('XO_%s_POST_1A_00' % name, v, i, 'TEST_WALL'))
            solid_list(s, objs)
            cx, cy = x0 + size / 2, y0 + size / 2
            put = [('TRN_' + name + '_GROUND', cx, cy, 5., 170.)] + [('XB_%s_TOWER_1A_00' % name, cx + dx, cy + dy, 5., 30.) for dx, dy in ((-60, -60), (60, -60), (60, 60), (-60, 60))]
            put += [('XO_%s_POST_1A_00' % name, cx + 20 * d, cy + 12, 5., 4.) for d in range(-4, 5)]
            scenery(s, number, put)
            scenery(s, zone, put[1:3])
            collision(s, number, x0, y0, x0 + size, y0 + size, 5.)
            add(name, number, s, 10000 + k, cx, cy, 170.)
            ids.append(zone)
            ring = [(x0, y0), (x0 + size, y0), (x0 + size, y0 + size / 2), (x0 + size, y0 + size), (x0, y0 + size), (x0, y0 + size / 2)]
            o = struct.pack('<HH', zone, 6) + struct.pack('<6f', x0, y0, x0 + size, y0 + size, cx, cy) + b''.join(struct.pack('<2f', *p) for p in ring)
            outlines.append(b'\x0b\0\0\0\x0b\0\0\0' + o)
    centres = {}
    for e in entries:
        n = struct.unpack_from('<I', e, 8)[0]
        if n < 2400: centres[n] = struct.unpack_from('<2f', e, 0x24)
    for z in ids:
        c = centres[z + 20]
        near = [n for n, p in centres.items() if math.hypot(p[0] - c[0], p[1] - c[1]) < 700]
        near.sort(key=lambda n: math.hypot(centres[n][0] - c[0], centres[n][1] - c[1]))
        body = struct.pack('<HHII', z, 0, 0, len(near)) + struct.pack('<%dH' % len(near), *near)
        lists.append((b'\x0b\0\0\0\x0b\0\0\0' + body).ljust(0xA4, b'\0'))
    header = struct.pack('<II', 20, len(ids)) + struct.pack('<%dH' % len(ids), *ids); header += b'\0' * (-len(header) % 16)
    vis = chunk(0x34151, header) + chunk(0x34152, b''.join(outlines)) + chunk(0x34153, b''.join(lists)) + chunk(0x34155, b'')
    layout = bytearray(chunk(0x34110, b''.join(entries)))
    layout += struct.pack('<II', 0, 120) + b'\0' * 120
    layout += chunk(0x80034150, vis)
    layout += struct.pack('<II', 0, 56) + b'\0' * 56
    open(folder + '/TRACKS/L4RA.BUN', 'wb').write(layout)
    stream.extend(b'\0' * (-len(stream) % 2048))
    open(folder + '/TRACKS/STREAML4RA.BUN', 'wb').write(stream)
    open(folder + '/SPEED2.EXE', 'wb').write(b'MZ' + b'\0' * 1022)
    # What a region of its own is made from (io/RegionCreate): the free-roam
    # track's entry, its road files, zones, start grid and map.
    os.makedirs(folder + '/GLOBAL', exist_ok=True); os.makedirs(folder + '/TRACKS/ROUTESL4RA', exist_ok=True)
    info = bytearray(0x128); info[:9] = b'FREE_ROAM'; info[0x20:0x20 + 20] = b'Location4\\Track_4000'; info[0x40:0x44] = b'L4RA'
    info[0x48:0x48 + 17] = b'Location4\\RegionA'; info[0x84] = 1; struct.pack_into('<HH', info, 0x8A, 4000, 4000); info[0xEC:0xF4] = b'\x08' * 8
    open(folder + '/GLOBAL/GLOBALB.BUN', 'wb').write(chunk(0x34201, bytes(info)))
    routes = folder + '/TRACKS/ROUTESL4RA/'
    open(routes + 'RoutesFreeRoam.bin', 'wb').write(chunk(0x80034121, b'\0' * 64))
    def path_zone(kind, x0, y0, x1, y1, height):
        ring = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
        return struct.pack('<I5fII4fIiiiHH', kind, (x0 + x1) / 2, (y0 + y1) / 2, 1, 0, height, 0, 0, x0, y0, x1, y1, 0, 0, 0, 0, 4, 0x44 + 32) + b''.join(struct.pack('<2f', *p) for p in ring)
    zones = [path_zone(2, -100, -100, 100, 100, 60), path_zone(16, -600, -480, 600, 480, 0), path_zone(14, 3900, 3900, 3950, 3950, 0)]
    open(routes + 'PathsFreeRoam.bin', 'wb').write(chunk(0x80034147, chunk(0x3414A, b''.join(zones))))
    def marker(name, slot, x, y, z, turn): return struct.pack('<IIIi3fIIIII', 0, 0, h(name), slot, x, y, z, 0, turn, 4000, 0, 0)
    grid = b''.join(marker('ForwardStartingPosition', k, 10. * k, 0, 5., 0x4000) for k in range(8)) + marker('ForwardStartLine', 0, 0, 20, 5., 0x4000)
    for name in ('TrackPosMarkersAll.bin', 'TrackPosMarkersFreeRoam.bin'):
        open(routes + name, 'wb').write(struct.pack('<II', 0x34146, 8 + len(grid)) + b'\x11' * 8 + grid)
    head = bytearray(0x400); head[0x40:0x4C] = b'TRACKMAP4000'; struct.pack_into('<I', head, 0x60, h('TRACKMAP4000'))
    open(folder + '/TRACKS/TRACKMAP4000.BIN', 'wb').write(head)
    print('region: %d sections, %d zones, stream %d KB' % (len(entries), len(ids), len(stream) // 1024))

# ------------------------------------------------------------------- the tracks

def text(t): b = t.encode(); return struct.pack('<I', len(b)) + b

def dds(w, hh, fourcc, blocks):
    f = bytearray(128); f[:4] = b'DDS '; struct.pack_into('<IIII', f, 4, 124, 0x1007, hh, w); struct.pack_into('<II4s', f, 76, 32, 4, fourcc)
    return bytes(f) + blocks

def dds_rgba(px):
    hh, w = px.shape[:2]
    f = bytearray(128); f[:4] = b'DDS '; struct.pack_into('<IIII', f, 4, 124, 0x100F, hh, w)
    struct.pack_into('<IIIIIIII', f, 76, 32, 0x41, 0, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000)
    return bytes(f) + px[..., [2, 1, 0, 3]].astype(np.uint8).tobytes()

def noise(w, hh, colour, amount=20, seed=1, lines=None):
    r = np.random.default_rng(seed)
    px = np.zeros((hh, w, 4), np.float32); px[..., :3] = colour; px[..., 3] = 255
    px[..., :3] += r.normal(0, amount, (hh, w, 1))
    if lines: px[:, w // 2 - 4:w // 2 + 4, :3] = lines
    return np.clip(px, 0, 255)

class Kn5:
    def __init__(self, version=6): self.v, self.t, self.m, self.n = version, [], [], []
    def texture(self, name, data): self.t.append((name, data)); return name
    def material(self, name, tex, shader='ksPerPixel', blend=0, test=0): self.m.append((name, tex, shader, blend, test)); return len(self.m) - 1
    def mesh(self, name, p, n, uv, i, mat, visible=1, renderable=1): self.n.append((name, p, n, uv, i, mat, visible, renderable))
    def save(self, path, offset=(0, 0, 0)):
        b = [b'sc6969', struct.pack('<I', self.v), struct.pack('<I', 0) if self.v > 5 else b'']
        b.append(struct.pack('<I', len(self.t)))
        for name, data in self.t: b += [struct.pack('<i', 1), text(name), struct.pack('<I', len(data)), data]
        b.append(struct.pack('<I', len(self.m)))
        for name, tex, shader, blend, test in self.m:
            b += [text(name), text(shader), struct.pack('<BB', blend, test), struct.pack('<I', 0) if self.v > 4 else b'']
            b += [struct.pack('<I', 1), text('ksDiffuse'), struct.pack('<f', .5) + b'\0' * 36]
            samplers = [('txNormal', 'flat.dds'), ('txDiffuse', tex)] if tex else []
            b.append(struct.pack('<I', len(samplers)))
            for k, (slot, t) in enumerate(samplers): b += [text(slot), struct.pack('<I', k), text(t)]
        def node(name, kids, m): return struct.pack('<I', 1) + text(name) + struct.pack('<IB', kids, 1) + struct.pack('<16f', *m)
        b.append(node('root', 1, (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)))
        b.append(node('moved', len(self.n), (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, *offset, 1)))
        for name, p, n, uv, i, mat, visible, renderable in self.n:
            assert len(p) <= 65535, name
            v = np.zeros((len(p), 11), np.float32); v[:, :3] = np.asarray(p) - offset; v[:, 3:6] = n; v[:, 6:8] = uv
            i = np.asarray(i).reshape(-1)
            b += [struct.pack('<I', 2), text(name), struct.pack('<IB', 0, 1), struct.pack('<BBB', 1, visible, 0), struct.pack('<I', len(p)), v.tobytes(),
                  struct.pack('<I', len(i)), i.astype(np.uint16).tobytes(), struct.pack('<IIff', mat, 0, 0, 0), struct.pack('<4f', 0, 0, 0, 1), struct.pack('<B', renderable)]
        open(path, 'wb').write(b''.join(b))
        print('%s: %d meshes, %d vertices, %.1f MB' % (os.path.basename(path), len(self.n), sum(len(m[1]) for m in self.n), os.path.getsize(path) / 1e6))

# KN5 is Y up: (x, height, z). A ground seen from above is counter-clockwise
# as x, -z.
def sheet(fx, nu, nv, flip=False):
    u, v = np.meshgrid(np.arange(nu), np.arange(nv), indexing='ij')
    p, uv = fx(u / (nu - 1), v / (nv - 1))
    a = (u[:-1, :-1] * nv + v[:-1, :-1]).reshape(-1)
    i = np.stack([a, a + nv, a + nv + 1, a, a + nv + 1, a + 1], 1)
    p = p.reshape(-1, 3); uv = uv.reshape(-1, 2)
    e1, e2 = p[i[:, 1]] - p[i[:, 0]], p[i[:, 2]] - p[i[:, 0]]
    f = np.cross(e1, e2); n = np.zeros_like(p)
    for k in range(6): np.add.at(n, i[:, k], f)
    n /= np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-9)
    if n[:, 1].mean() < 0: n = -n; i = i[:, [0, 2, 1, 3, 5, 4]]
    if flip: i = i[:, [0, 2, 1, 3, 5, 4]]     # wound against its normals, as some exporters do
    return p, n, uv, i

def circuit(path, rx, rz, height, big, seed, version=6, split=False, named=True):
    os.makedirs(path, exist_ok=True)
    random.seed(seed)
    hill = lambda x, z: height + 6 * np.sin(x / 170.) + 5 * np.cos(z / 140.)
    r = lambda a: 1 + .18 * np.sin(3 * a + seed) + .07 * np.sin(7 * a)
    k = Kn5(version)
    k.texture('flat.dds', dds(4, 4, b'DXT1', b'\0' * 8))
    k.texture('asphalt.dds', dds_rgba(noise(1024, 1024, (74, 74, 80), 14, 1, (225, 225, 215))))
    g = noise(512, 512, (72, 104, 46), 22, 2); g[..., 3] = 90            # gloss in the alpha of an opaque one
    k.texture('grass.dds', dds_rgba(g))
    leaf = noise(256, 256, (46, 92, 34), 25, 3); yy, xx = np.mgrid[0:256, 0:256]
    leaf[..., 3] = np.where((np.hypot(xx - 128, yy - 110) < 95) | ((abs(xx - 128) < 9) & (yy > 100)), 255, 0)
    k.texture('tree.dds', dds_rgba(leaf))
    k.texture('kerb.dds', dds(64, 64, b'DXT1', dxt1(64, 64, (190, 40, 36))))
    try:
        import io
        from PIL import Image
        f = io.BytesIO(); Image.fromarray(noise(300, 200, (170, 172, 176), 10, 5)[..., :3].astype(np.uint8)).save(f, 'PNG'); k.texture('concrete.png', f.getvalue())
    except ImportError: k.texture('concrete.png', dds(64, 64, b'DXT1', dxt1(64, 64, (170, 172, 176))))
    k.texture('broken.dds', b'not a picture at all')
    A, G, T, K, C = (k.material(*m) for m in (('asphalt', 'asphalt.dds'), ('grass', 'grass.dds', 'ksMultilayer'), ('tree', 'tree.dds', 'ksTree'),
                                              ('kerb', 'kerb.dds'), ('concrete', 'concrete.png')))
    B, P = k.material('broken', 'broken.dds'), k.material('plain', None)
    for i in range(60): k.texture('ad%d.dds' % i, dds_rgba(noise(256, 128, (random.randrange(40, 230), random.randrange(40, 230), random.randrange(40, 230)), 8, 10 + i)))
    ads = [k.material('ad%d' % i, 'ad%d.dds' % i) for i in range(60)]
    along, around_ = (2400 if big else 900), 2 * math.pi
    def ribbon(lo, hi, lift, tile):
        def f(u, v):
            a = u * around_; w = lo + (hi - lo) * v
            x, z = rx * r(a) * np.cos(a), rz * r(a) * np.sin(a)
            d = np.hypot(x, z); x2, z2 = x + x / d * w, z + z / d * w
            return np.stack([x2, hill(x, z) + lift, z2], -1), np.stack([v, u * tile], -1)
        return f
    pre = '1' if named else 'x'
    p, n, uv, i = sheet(ribbon(-7, 7, .06, 220), along, 9 if big else 7, flip=True)
    k.mesh(pre + 'ROAD_main', p, n, uv, i, A)
    for side, (lo, hi) in enumerate(((-8.2, -7), (7, 8.2))):
        p, n, uv, i = sheet(ribbon(lo, hi, .08, 900), along, 3); k.mesh('%d%s' % (side + 2, 'KERB_%d' % side) if named else 'kerb%d' % side, p, n, uv, i, K)
    # Walls: drawn, and apart from them the solid ones nobody sees.
    for side, w in enumerate((-13, 13)):
        def f(u, v, w=w):
            a = u * around_; x, z = rx * r(a) * np.cos(a), rz * r(a) * np.sin(a); d = np.hypot(x, z)
            return np.stack([x + x / d * w, hill(x, z) + v * 1.2 - .1, z + z / d * w], -1), np.stack([u * 400, 1 - v], -1)
        p, n, uv, i = sheet(f, along, 2)
        k.mesh('wall_%d' % side, p, n, uv, i, C)
        if named: k.mesh('4WALL_%d' % side, p, n, uv, i, P, 1, 0)
    # Terrain, four meshes of one texture: joined they pass 65535 vertices.
    ext = 1.5 * max(rx, rz); m = 250 if big else 120
    for q in range(4):
        ox, oz = (q % 2 - 1) * ext, (q // 2 - 1) * ext
        def f(u, v): x, z = ox + u * ext, oz + v * ext; return np.stack([x, hill(x, z) - .25, z], -1), np.stack([x / 8, z / 8], -1)
        p, n, uv, i = sheet(f, m, m); k.mesh('5GRASS_%d' % q if named else 'terrain%d' % q, p, n, uv, i, G)
    p, n, uv, i = sheet(lambda u, v: (np.stack([(u - .5) * 60 + rx, hill(rx, 0) + .2 + 0 * u, (v - .5) * 60], -1), np.stack([u, v], -1)), 255, 255)
    k.mesh('dense', p, n, uv, i, G)          # 65025 vertices in 60 m
    for d in range(3):                       # and three times that with one texture in one zone: one model could not hold them
        p, n, uv, i = sheet(lambda u, v: (np.stack([(u - .5) * 18 - rx * .4, hill(-rx * .4, 0) + 1 + d + 0 * u, (v - .5) * 18], -1), np.stack([u, v], -1)), 255, 255)
        k.mesh('statue%d' % d, p, n, uv, i, C)
    if split: k.save(path + '/%s_1.kn5' % os.path.basename(path), (10, 0, -20)); objs = Kn5(version); objs.t, objs.m = k.t, k.m
    else: objs = k
    # Trees: crossed cards; and boards with a texture of their own each.
    P2, N2, U2, I2 = [], [], [], []
    for t in range(4000 if big else 900):
        a, w = random.random() * around_, random.choice((-1, 1)) * random.uniform(18, 90)
        x, z = rx * r(a) * math.cos(a), rz * r(a) * math.sin(a); d = math.hypot(x, z); x += x / d * w; z += z / d * w; y = float(hill(x, z)) - .3
        for ax, az in ((3, 0), (0, 3)):
            b = len(P2)
            P2 += [(x - ax, y, z - az), (x + ax, y, z + az), (x + ax, y + 8, z + az), (x - ax, y + 8, z - az)]; N2 += [(az / 3, 0, -ax / 3)] * 4
            U2 += [(0, 1), (1, 1), (1, 0), (0, 0)]; I2 += [b, b + 1, b + 2, b, b + 2, b + 3]
    objs.mesh('trees', P2, N2, U2, I2, T)
    for j, mat in enumerate(ads + [B, P]):
        a = j / 62 * around_; x, z = rx * r(a) * math.cos(a) * 1.05, rz * r(a) * math.sin(a) * 1.05; y = float(hill(x, z))
        objs.mesh('board%d' % j, [(x - 4, y, z), (x + 4, y, z), (x + 4, y + 3, z), (x - 4, y + 3, z)], [(0, 0, -1)] * 4, [(0, 1), (1, 1), (1, 0), (0, 0)], [0, 1, 2, 0, 2, 3], mat)
    p, n, uv, i = sheet(lambda u, v: (np.stack([(u - .5) * 9000, 0 * u - 60, (v - .5) * 9000], -1), np.stack([u, v], -1)), 2, 2)
    objs.mesh('SKYBOX_low', p, n, uv, i, P)
    objs.save(path + ('/%s_2.kn5' if split else '/%s.kn5') % os.path.basename(path), (10, 0, -20))

if __name__ == '__main__':
    out = sys.argv[1]; big = '--big' in sys.argv
    game(out + '/game')
    if big: circuit(out + '/tracks/bigring', 900, 700, 120, True, 3)
    else:
        circuit(out + '/tracks/alpha', 380, 300, 40, False, 1, split=True)
        circuit(out + '/tracks/beta', 260, 220, -15, False, 2, version=5)
        circuit(out + '/tracks/gamma', 200, 180, 0, False, 4, version=6, named=False)
