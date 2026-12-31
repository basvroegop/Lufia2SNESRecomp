#!/usr/bin/env python3
"""Turn a 3D scene of a map (map_XX.l2t3) into a model file (map_XX.l2m).

    python3 pack_town.py <rom> <map_XX.l2t3> <map_XX.l2m>

A scene holds pictures and tile numbers of the game, so it cannot be passed
on. A model holds the mesh and, for each tile of the scene's pictures, a
recipe: which tile of the map goes there and which of its pixels. The game
follows it with the player's own ROM (src/lufia2_hd2d_model.c, where the
format is described) and gets the same scene, byte for byte.

Needs numpy and Pillow.
"""
import os
import struct
import sys
import zlib

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'hd2d_editor'))
import l2maps   # noqa: E402

LAYERS = 8
OP_EMPTY, OP_OWN, OP_COPY, OP_MASK, OP_PARTS = range(5)
B_LOWER, B_UPPER, B_BOTH, B_FULL, B_WORD, B_COLOUR, B_OWN = range(7)
MAX_PARTS = 64
BLACK = 0xff000000      # RGBA in memory, read as a little-endian word


def split(im, TW, TH):
    """(H, W) words -> (tiles, 64)."""
    return im.reshape(TH, 8, TW, 8).transpose(0, 2, 1, 3).reshape(TH * TW, 64)


def join(t, TW, TH):
    return t.reshape(TH, TW, 8, 8).transpose(0, 2, 1, 3).reshape(TH * 8, TW * 8)


def over(top, under):
    return np.where(top >> 24, top, under)


def tile_picture(m, word):
    im = m._tile_image(word)
    return np.frombuffer(im.tobytes(), '<u4')


def solid(im):
    """What build_town.py's solid() makes: four steps of growing outwards."""
    im = im.copy()
    for _ in range(4):
        base = im.copy()
        empty = (im >> 24) == 0
        for axis, step in ((1, 1), (1, -1), (0, 1), (0, -1)):
            sh = np.roll(base, step, axis)
            mask = empty & ((sh >> 24) != 0)
            im[mask] = sh[mask]
            empty &= ~mask
    return im


class Rebuild:
    """The map's own pictures, as the game's side makes them."""

    def __init__(self, m):
        self.m = m
        TW, TH = self.TW, self.TH = m.width * 2, m.height * 2
        ty, tx = np.divmod(np.arange(TW * TH), TW)
        cell, sub = (ty // 2) * m.width + tx // 2, (tx % 2) * 2 + ty % 2
        self.words = []
        for layer in (0, 1):
            w = []
            for c, k in zip(cell, sub):
                b = m.cells[layer][c] & l2maps.CELL_BLOCK
                w.append(m.blocks[b][k] if b < m.block_count else 0xffff)
            self.words.append(np.array(w, '<u2'))
        blank = np.zeros(64, '<u4')
        pic = {w: tile_picture(m, w) for w in {int(x) for l in self.words for x in l} - {0xffff}}
        pic[0xffff] = blank
        lo, up = (np.stack([pic[int(w)] for w in l]) for l in self.words)
        both = over(up, lo)
        p0 = ((self.words[0] & 0x2000 != 0) & (self.words[0] != 0xffff))[:, None]
        p1 = ((self.words[1] & 0x2000 != 0) & (self.words[1] != 0xffff))[:, None]
        # Mode 1: lower, upper, then the same of the tiles with priority. The
        # lower layer lies on the backdrop, so with priority it covers.
        back = np.uint32(BLACK)
        low = over(lo, back)
        full = np.where(p0, back, low)
        full = np.where(~p1, over(up, full), full)
        full = np.where(p0, low, full)
        full = np.where(p1, over(up, full), full)
        self.base = [lo, up, both, full]

    def own(self, layer, done):
        if layer == 0:
            return over(self.base[B_LOWER], np.uint32(BLACK))
        if layer < 5:
            return self.base[layer - 1]
        return split(solid(join(done[layer - 4], self.TW, self.TH)), self.TW, self.TH)


def layout_crc(m):
    """What a model relies on: the map's size, its blocks, and which stands where."""
    d = struct.pack('<HH', m.width, m.height)
    for layer in (0, 1):
        d += np.array([c & l2maps.CELL_BLOCK for c in m.cells[layer]], '<u2').tobytes()
    d += np.array(m.blocks, '<u2').tobytes()
    return zlib.crc32(d)


def find_paste(rom, new, xs, ys, TW, TH):
    # Whole cells.
    x0, x1, y0, y1 = xs.min() & ~1, xs.max() | 1, ys.min() & ~1, ys.max() | 1
    want = new[:, y0:y1 + 1, x0:x1 + 1]
    h, w = y1 - y0 + 1, x1 - x0 + 1
    for sy in range(0, TH - h + 1, 2):
        for sx in range(0, TW - w + 1, 2):
            if sx <= x1 and x0 < sx + w and sy <= y1 and y0 < sy + h:
                continue            # over itself
            if (rom[:, sy:sy + h, sx:sx + w] == want).all():
                return tuple(int(v) for v in (x0, x1, y0, y1, sx, sy))
    return None


def find_pastes(m, words):
    """A scene can be built from the map as the game changes it later on, with
    cells from the map's own stock (build_town.py's extras `paste`): the tiles
    that differ from the ROM's, and where on the map the same ones stand."""
    TW, TH = m.width * 2, m.height * 2
    rom = np.stack(Rebuild(m).words).reshape(2, TH, TW)
    new = words.reshape(2, TH, TW)
    ys, xs = np.nonzero((rom != new).any(0))
    if not len(ys):
        return []
    whole = find_paste(rom, new, xs, ys, TW, TH)
    if whole:
        return [whole]
    # More than one: what lies further than eight cells apart is another's.
    out, left = [], set(zip(xs.tolist(), ys.tolist()))
    while left:
        part, todo = [], [left.pop()]
        while todo:
            x, y = todo.pop()
            part.append((x, y))
            near = {q for q in left if abs(q[0] - x) <= 16 and abs(q[1] - y) <= 16}
            left -= near
            todo += near
        px, py = (np.array(q) for q in zip(*part))
        found = find_paste(rom, new, px, py, TW, TH)
        if not found:
            break
        out.append(found)
    else:
        return sorted(out)
    # Cell by cell (grass that has grown, map 62): each from a cell that
    # stays as the ROM has it, so that the order does not matter.
    differ = (rom != new).any(0)
    kept = [(x, y) for y in range(0, TH, 2) for x in range(0, TW, 2)
            if not differ[y:y + 2, x:x + 2].any()]
    source = {rom[:, y:y + 2, x:x + 2].tobytes(): (x, y) for x, y in reversed(kept)}
    cells = sorted({(int(x) & ~1, int(y) & ~1) for x, y in zip(xs, ys)})
    found = [source.get(new[:, y:y + 2, x:x + 2].tobytes()) for x, y in cells]
    if all(found) and len(cells) <= 256:
        return [(x, x + 1, y, y + 1) + q for (x, y), q in zip(cells, found)]
    raise SystemExit('the scene was built from another map than the ROM holds')


def leave_out_upper(m):
    """Under the sea the upper layer is water, which the game lays over the
    scene itself: the scene has none of it (build_town.py's extras `veil`)."""
    m.blocks = list(m.blocks) + [(0, 0, 0, 0)]
    m.block_count = len(m.blocks)
    m.cells[1][:] = [(c & ~l2maps.CELL_BLOCK) | (m.block_count - 1) for c in m.cells[1]]


def paste(m, p):
    x0, x1, y0, y1, sx, sy = (v // 2 for v in p)
    for cells in m.cells:
        for y in range(y1 - y0 + 1):
            for x in range(x1 - x0 + 1):
                cells[(y0 + y) * m.width + x0 + x] = cells[(sy + y) * m.width + sx + x]


def bits(mask):
    return np.packbits(mask.astype('u1'), bitorder='little').tobytes()


def recipes(r, layers, report):
    n = r.TW * r.TH
    assert n <= 0x10000
    done, out = [], b''
    # Tiles a copy or a part may come from.
    cand, where = [], []
    for b in (B_LOWER, B_UPPER, B_BOTH, B_FULL):
        u, at = np.unique(r.base[b], axis=0, return_index=True)
        cand.append(u)
        where += [(b, int(i)) for i in at]
    words = sorted({int(w) & 0xdfff for bl in r.m.blocks for w in bl})
    cand.append(np.stack([tile_picture(r.m, w) for w in words]))
    where += [(B_WORD, w) for w in words]
    # One colour of the map's palette, for the few pixels no tile has there.
    rgb = np.array([c[0] | c[1] << 8 | c[2] << 16 | BLACK for c in r.m._rgb], '<u4')
    cand.append(np.repeat(rgb[:, None], 64, 1))
    where += [(B_COLOUR, c) for c in range(len(rgb))]
    cand = np.concatenate(cand)
    for k in range(LAYERS):
        want, own = layers[k], r.own(k, done)
        index = {}
        for i in range(n):
            index.setdefault(own[i].tobytes(), i)
        ops, args = np.zeros(n, 'u1'), []
        pos, masks, parts = [], [], []
        for i in range(n):
            t = want[i]
            if (t == own[i]).all():
                ops[i] = OP_OWN if t.any() else OP_EMPTY
                if not t.any():
                    ops[i] = OP_EMPTY
                continue
            if not t.any():
                ops[i] = OP_EMPTY
                continue
            j = index.get(t.tobytes())
            if j is not None:
                ops[i] = OP_COPY
                pos.append(j)
                continue
            left = t != 0
            if (t[left] == own[i][left]).all():
                ops[i] = OP_MASK
                masks.append(bits(left))
                continue
            ops[i] = OP_PARTS
            some, own_same = [], (own[i] == t)
            while left.any():
                hit = (cand == t) & left
                count = hit.sum(1)
                j = int(count.argmax())
                mine = own_same & left
                if mine.sum() >= max(1, count[j]):
                    b, p, h = B_OWN, i, mine
                else:
                    if not count[j]:
                        raise SystemExit('layer %d tile %d,%d: a colour %08x not of the map'
                                         % (k, i % r.TW, i // r.TW, t[left][0]))
                    (b, p), h = where[j], hit[j]
                some.append(struct.pack('<BH', b, p) + bits(h))
                left &= ~h
            if len(some) > MAX_PARTS:
                raise SystemExit('too many parts')
            parts.append(bytes([len(some)]) + b''.join(some))
        done.append(want)
        painted = sum(1 for q in parts for a in range(1, len(q), 11) if q[a] == B_COLOUR)
        c = np.bincount(ops, minlength=5)
        report.append('picture %d: %d empty, %d own, %d copies, %d cut out, %d in parts (%.1f each, %d of one colour)'
                      % ((k,) + tuple(c) + (sum(p[0] for p in parts) / max(1, len(parts)), painted)))
        out += ops.tobytes() + np.array(pos, '<u2').tobytes() + b''.join(masks) + b''.join(parts)
    return out


def planes(a):
    """Words column by column, each in four planes of bytes."""
    a = np.ascontiguousarray(a, '<u4')
    return b''.join(a[:, c].copy().view('u1').reshape(-1, 4).T.tobytes() for c in range(a.shape[1]))


def mesh(v):
    """Each vertex once, as the difference with the one before it, and an index."""
    n = len(v)
    u, first, inv = np.unique(v, axis=0, return_index=True, return_inverse=True)
    order = np.argsort(first)
    rank = np.empty(len(order), 'i8')
    rank[order] = np.arange(len(order))
    idx, u = rank[inv.ravel()], u[order]
    delta = u.copy()
    delta[1:] = u[1:] - u[:-1]              # modulo 2^32
    # How far back from the next new one (0: that one).
    newest = np.concatenate([[0], np.maximum.accumulate(idx)[:-1] + 1])
    return struct.pack('<II', n, len(u)) + planes(delta) + planes((newest - idx).astype('<u4')[:, None])


def tail(f, r):
    TW, TH = r.TW, r.TH
    n = TW * TH
    if f.read(4) != b'TIL1' or struct.unpack('<II', f.read(8)) != (TW, TH):
        raise SystemExit('a scene without its tiles')
    words = np.frombuffer(f.read(n * 4), '<u2').reshape(2, n)
    if not (words[0] == r.words[0]).all() or not (words[1] == r.words[1]).all():
        raise SystemExit('the scene was built from another map than the ROM holds')
    out = f.read(n)
    sizes = {b'STD1': 10, b'CST1': 40, b'DOR1': 16, b'FIR1': 8, b'BND1': 4, b'CUT1': 16, b'UPR1': 8, b'FLD1': 20, b'BRG1': 10}
    while True:
        tag = f.read(4)
        if not tag:
            return out
        if tag not in sizes:
            raise SystemExit('unknown chunk %r' % tag)
        count = struct.unpack('<I', f.read(4))[0]
        data = f.read(count * sizes[tag])
        if tag == b'CUT1':
            # Tile words are the ROM's: say where on the map they are.
            new = b''
            for i in range(count):
                tx, ty, lw, uw = struct.unpack_from('<4H', data, i * 16)
                at = [np.flatnonzero(r.words[l] == w) for l, w in ((0, lw), (1, uw))]
                if not len(at[0]) or not len(at[1]):
                    raise SystemExit('cut-out %d,%d: a tile that is nowhere on the map' % (tx, ty))
                new += struct.pack('<4H', tx, ty, at[0][0], at[1][0]) + data[i * 16 + 8:i * 16 + 16]
            data = new
        out += tag + struct.pack('<I', count) + data


def pack(rom_path, scene, model):
    f = open(scene, 'rb')
    if f.read(4) != b'L2T3':
        raise SystemExit('%s: not a scene' % scene)
    version, map_id, TW, TH, count = struct.unpack('<5I', f.read(20))
    m = l2maps.load_map(l2maps.Rom(rom_path), map_id)
    crc = layout_crc(m)
    at = f.tell()
    f.seek(count * (8 + TW * TH * 256), 1)
    f.seek(struct.unpack('<I', f.read(4))[0] * 40 + 12, 1)
    words, pastes, veil = np.frombuffer(f.read(TW * TH * 4), '<u2'), [], False
    if (TW, TH) == (m.width * 2, m.height * 2):
        veil = not words[TW * TH:].any() and Rebuild(m).words[1].any()
        if veil:
            leave_out_upper(m)
        pastes = find_pastes(m, words)
    f.seek(at)
    for p in pastes:
        paste(m, p)
    r = Rebuild(m)
    if version != 1 or count != LAYERS or (TW, TH) != (r.TW, r.TH):
        raise SystemExit('%s: not a scene of this map' % scene)
    layers = []
    for _ in range(count):
        w, h = struct.unpack('<II', f.read(8))
        if (w, h) != (TW * 8, TH * 8):
            raise SystemExit('a picture of another size')
        layers.append(split(np.frombuffer(f.read(w * h * 4), '<u4').reshape(h, w), TW, TH))
        # A see-through pixel has no colour.
        assert not (layers[-1][(layers[-1] >> 24) == 0]).any()
    report = []
    # Versions 2 and 3 only where needed: older games read version 1.
    body = struct.pack('<5I', 3 if veil else 2 if pastes else 1, map_id, TW, TH, crc)
    if veil:
        report.append('the upper layer left out')
    if pastes or veil:
        body += struct.pack('<I', len(pastes)) + b''.join(struct.pack('<6H', *p) for p in pastes)
        report += ['pasted: tiles %d-%d x %d-%d from %d,%d' % p for p in pastes]
    body += recipes(r, layers, report)
    n, = struct.unpack('<I', f.read(4))
    body += mesh(np.frombuffer(f.read(n * 40), '<u4').reshape(n, 10))
    body += tail(f, r)
    z = zlib.compressobj(9, zlib.DEFLATED, -15)
    # stb's decoder reads a little past the end.
    packed = z.compress(body) + z.flush() + bytes(4)
    with open(model, 'wb') as o:
        o.write(b'L2M1' + struct.pack('<II', len(body), zlib.crc32(body)) + packed)
    print('map %02X: %d vertices, %d KB of model (scene %d KB)'
          % (map_id, n, (len(packed) + 12) // 1024, os.path.getsize(scene) // 1024))
    for line in report:
        print('  ' + line)


if __name__ == '__main__':
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    pack(*sys.argv[1:])
