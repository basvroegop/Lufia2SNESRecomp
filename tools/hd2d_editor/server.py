#!/usr/bin/env python3
"""HD-2D object editor for Lufia II field maps: a small local web server.

    python3 server.py --rom lufia2.sfc --objects assets/hd2d [--port 8777]

Serves the single-page editor in static/ and a JSON API on 127.0.0.1. Map pictures
are rendered from the ROM in memory and never written to disk; the only files this
server writes are the object files map_XX.txt in the objects folder.

API (map ids are two hex digits):
  GET  /api/maps                    map list with object counts
  GET  /api/map/<id>                sizes, name, tile words of both layers (base64 u16 LE),
                                    per-cell blocked/ground bits, per-tile upper-opaque bits
  GET  /api/map/<id>/lower.png      lower layer (BG2), upper.png upper layer (BG1)
  GET  /api/objects/<id>            objects of a map as JSON
  PUT  /api/objects/<id>            replace them (normalised, written atomically)
  POST /api/findall/<id>            {"object": ...}: copy the object onto every other map
                                    where the same picture occurs; returns counts per map
"""
import argparse
import base64
import collections
import json
import os
import re
import sys
import tempfile
import threading
from array import array
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import l2maps  # noqa: E402

STATIC = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'static')
STATIC_FILES = {'/': 'index.html', '/index.html': 'index.html',
                '/editor.js': 'editor.js', '/editor.css': 'editor.css'}
CONTENT_TYPES = {'.html': 'text/html; charset=utf-8', '.js': 'text/javascript; charset=utf-8',
                 '.css': 'text/css; charset=utf-8'}

# --- object files ------------------------------------------------------------------
# One parser and one serialiser for the text format; the browser only speaks JSON.

MAGIC = 'lufia2-hd2d-objects 1'
LOWER, UPPER = 1, 2
LAYER_CODE = {LOWER: 'l', UPPER: 'u', LOWER | UPPER: 'b'}
CODE_LAYER = {v: k for k, v in LAYER_CODE.items()}
MAX_RUN = 4096
MAX_EAVE = 254
MAX_SINK = 31


def _run(tok):
    a, _, b = tok.partition('-')
    a, b = int(a), int(b) if b else int(a)
    if a < 0 or b < a or b - a > MAX_RUN:
        raise ValueError(tok)
    return range(a, b + 1)


def _eave(value):
    """Wall height in tile rows: 1..MAX_EAVE, anything else means none (0)."""
    try:
        n = int(value)
    except (TypeError, ValueError):
        return 0
    return n if 0 < n <= MAX_EAVE else 0


def _sink(value):
    """Tile rows a floor lies below the ground: 1..MAX_SINK, anything else means it does not (0)."""
    try:
        n = int(value)
    except (TypeError, ValueError):
        return 0
    return n if 0 < n <= MAX_SINK else 0


def parse_objects(text):
    """Object file text -> [{'kind', 'name', 'eave', 'eaves': {tx: rows}, 'sink',
    'tiles': {(tx, ty): mask}, 'foot': {(tx, ty)}}].
    'eave' is the wall height in tile rows, 0 for none (the whole object stands upright);
    'eaves' gives single tile columns a height of their own (a gable);
    'sink' is how many tile rows the object lies below the ground, 0 when it stands on it.
    Tolerant: blank lines, comments, unknown and malformed lines are skipped."""
    objs, cur = [], None
    for line in text.splitlines():
        parts = line.split()
        if not parts or parts[0].startswith('#'):
            continue
        try:
            if parts[0] == 'object' and len(parts) >= 2:
                name = line.split(None, 2)[2].strip() if len(parts) > 2 else ''
                cur = {'kind': parts[1], 'name': name, 'eave': 0, 'eaves': {}, 'sink': 0, 'tiles': {},
                       'foot': set()}
                objs.append(cur)
            elif parts[0] == 'sink' and cur is not None and len(parts) == 2:
                cur['sink'] = _sink(parts[1])
            elif parts[0] == 'eave' and cur is not None and len(parts) == 2:
                cur['eave'] = _eave(parts[1])
            elif parts[0] == 'eave' and cur is not None and len(parts) > 2:
                rows = _eave(parts[1])
                for run in parts[2:]:
                    if rows:
                        cur['eaves'].update((tx, rows) for tx in _run(run))
            elif parts[0] == 'row' and cur is not None and len(parts) >= 2:
                ty = int(parts[1])
                # Pairs of run and mask. A run without its mask used to be
                # dropped without a word (Alunze: "24-35 38-69 l" lost a
                # whole stretch of water), so say so.
                if len(parts) % 2:
                    sys.stderr.write('objects: row %d of %r has a run without a mask: %s\n'
                                     % (ty, cur['name'], line.strip()))
                for run, code in zip(parts[2::2], parts[3::2]):
                    mask = CODE_LAYER.get(code)
                    if not mask:
                        sys.stderr.write('objects: row %d of %r: %r is not a mask (u, l or b): %s\n'
                                         % (ty, cur['name'], code, line.strip()))
                    if mask:
                        for tx in _run(run):
                            cur['tiles'][(tx, ty)] = cur['tiles'].get((tx, ty), 0) | mask
            elif parts[0] == 'foot' and cur is not None and len(parts) >= 2:
                ty = int(parts[1])
                for run in parts[2:]:
                    cur['foot'].update((tx, ty) for tx in _run(run))
        except ValueError:
            continue
    return objs


def normalise(objs, width, height):
    """Clip to the map, give each (tile, layer) to the first object that has it, keep
    only foot tiles that are tiles of their object, drop empty objects."""
    tw, th = width * 2, height * 2
    taken, out = set(), []
    for o in objs:
        kind = re.sub(r'\s+', '', str(o.get('kind') or '')) or 'other'
        name = ' '.join(str(o.get('name') or '').split())
        tiles = {}
        for (tx, ty), mask in sorted(o['tiles'].items(), key=lambda kv: (kv[0][1], kv[0][0])):
            if not (0 <= tx < tw and 0 <= ty < th):
                continue
            keep = 0
            for bit in (LOWER, UPPER):
                if mask & bit and (tx, ty, bit) not in taken:
                    taken.add((tx, ty, bit))
                    keep |= bit
            if keep:
                tiles[(tx, ty)] = keep
        if tiles:
            # A floor that lies lower does not stand: it has no walls and no foot line.
            sink = _sink(o.get('sink'))
            eave = 0 if sink else _eave(o.get('eave'))
            columns = {tx for tx, _ in tiles}
            # A column's own height needs the object's, and differs from it.
            eaves = {int(tx): _eave(rows) for tx, rows in (o.get('eaves') or {}).items()}
            eaves = {tx: rows for tx, rows in eaves.items() if eave and rows and rows != eave and tx in columns}
            out.append({'kind': kind, 'name': name, 'eave': eave, 'eaves': eaves, 'sink': sink, 'tiles': tiles,
                        'foot': set() if sink else {t for t in o['foot'] if t in tiles}})
    return out


def _runs(xs):
    """Sorted ints -> [(first, last)] of consecutive runs."""
    runs = []
    for x in xs:
        if runs and runs[-1][1] == x - 1:
            runs[-1][1] = x
        else:
            runs.append([x, x])
    return runs


def _fmt(a, b):
    return str(a) if a == b else '%d-%d' % (a, b)


def serialise(map_id, width, height, objs):
    """Normalised objects -> canonical file text."""
    out = [MAGIC, '# Lufia II HD-2D standing objects, edited with tools/hd2d_editor',
           'map %02X %d %d' % (map_id, width, height)]
    for o in objs:
        out.append(('object %s %s' % (o['kind'], o['name'])).rstrip())
        if o.get('sink'):
            out.append('sink %d' % o['sink'])
        if o.get('eave'):
            out.append('eave %d' % o['eave'])
            by_rows = collections.defaultdict(list)
            for tx, rows in (o.get('eaves') or {}).items():
                by_rows[rows].append(tx)
            for rows in sorted(by_rows):
                out.append('eave %d %s' % (rows, ' '.join(_fmt(a, b) for a, b in _runs(sorted(by_rows[rows])))))
        rows = collections.defaultdict(list)
        for (tx, ty), mask in o['tiles'].items():
            rows[ty].append((tx, mask))
        for ty in sorted(rows):
            runs = []                               # [first, last, mask]
            for tx, mask in sorted(rows[ty]):
                if runs and runs[-1][1] == tx - 1 and runs[-1][2] == mask:
                    runs[-1][1] = tx
                else:
                    runs.append([tx, tx, mask])
            out.append('row %d %s' % (ty, ' '.join('%s %s' % (_fmt(a, b), LAYER_CODE[m]) for a, b, m in runs)))
        feet = collections.defaultdict(list)
        for tx, ty in o['foot']:
            feet[ty].append(tx)
        for ty in sorted(feet):
            out.append('foot %d %s' % (ty, ' '.join(_fmt(a, b) for a, b in _runs(sorted(feet[ty])))))
    return '\n'.join(out) + '\n'


def to_json(objs):
    return [{'kind': o['kind'], 'name': o['name'], 'eave': o.get('eave', 0), 'sink': o.get('sink', 0),
             'eaves': [[tx, rows] for tx, rows in sorted((o.get('eaves') or {}).items())],
             'tiles': [[tx, ty, m] for (tx, ty), m in sorted(o['tiles'].items(), key=lambda kv: (kv[0][1], kv[0][0]))],
             'foot': [[tx, ty] for tx, ty in sorted(o['foot'], key=lambda t: (t[1], t[0]))]} for o in objs]


def from_json(items):
    objs = []
    for it in items:
        tiles = {}
        for t in it.get('tiles', []):
            tx, ty, m = int(t[0]), int(t[1]), int(t[2]) & 3
            if m:
                tiles[(tx, ty)] = tiles.get((tx, ty), 0) | m
        objs.append({'kind': it.get('kind', 'other'), 'name': it.get('name', ''),
                     'eave': _eave(it.get('eave')), 'sink': _sink(it.get('sink')),
                     'eaves': {int(e[0]): int(e[1]) for e in it.get('eaves', [])}, 'tiles': tiles,
                     'foot': {(int(f[0]), int(f[1])) for f in it.get('foot', [])}})
    return objs


def write_atomic(path, text):
    """Write via a temp file in the same folder and os.replace (the game reloads on change)."""
    folder = os.path.dirname(path)
    os.makedirs(folder, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix='.' + os.path.basename(path) + '.', suffix='.tmp', dir=folder)
    try:
        with os.fdopen(fd, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, 0o644)
        os.replace(tmp, path)
    except BaseException:
        if os.path.exists(tmp):
            os.unlink(tmp)
        raise


# --- maps --------------------------------------------------------------------------

def tile_words(m):
    """Tilemap words of both layers as two array('H'), row-major over 8x8 tiles.
    A tile's word depends only on its cell's block, so it is looked up once per block."""
    tw = m.width * 2
    out = []
    for layer in (0, 1):
        a = array('H', bytes(2 * tw * m.height * 2))
        seen = {}
        for cy in range(m.height):
            for cx in range(m.width):
                b = m.block(layer, cx, cy)
                ws = seen.get(b)
                if ws is None:
                    ws = seen[b] = [m.tile(layer, 2 * cx + dx, 2 * cy + dy) for dy in (0, 1) for dx in (0, 1)]
                i = 2 * cy * tw + 2 * cx
                a[i], a[i + 1], a[i + tw], a[i + tw + 1] = ws
        out.append(a)
    return out


def _b64(a):
    if isinstance(a, array) and sys.byteorder == 'big':
        a = array(a.typecode, a)
        a.byteswap()
    return base64.b64encode(bytes(a)).decode('ascii')


class MapEntry:
    def __init__(self, m):
        self.m = m
        self.words = tile_words(m)
        self._img = {}
        self._png = {}

    def image(self, layer):
        if layer not in self._img:
            self._img[layer] = self.m.render(layer)
        return self._img[layer]

    def png(self, layer):
        if layer not in self._png:
            buf = BytesIO()
            self.image(layer).save(buf, 'PNG', compress_level=1)
            self._png[layer] = buf.getvalue()
        return self._png[layer]

    def info(self, map_id):
        m = self.m
        cells = [(cx, cy) for cy in range(m.height) for cx in range(m.width)]
        blocked = bytes(1 if m.blocked(cx, cy) else 0 for cx, cy in cells)
        edge = {'top': 1, 'left': 2, 'bottom': 4, 'right': 8}
        walls = bytes(sum(edge.get(s, 0) for s in m.walls(cx, cy)) for cx, cy in cells)
        alpha = self.image(1).getchannel('A').reduce(8)       # >0 where any pixel is opaque
        opaque = bytes(1 if v else 0 for v in alpha.tobytes())
        # Ground-like: the cell's lower block also occurs on at least 2 cells whose
        # upper layer shows nothing at all.
        tw = m.width * 2
        bare = collections.Counter(
            m.block(0, cx, cy) for cx, cy in cells
            if not any(opaque[(2 * cy + dy) * tw + 2 * cx + dx] for dy in (0, 1) for dx in (0, 1)))
        ground = bytes(1 if bare[m.block(0, cx, cy)] >= 2 else 0 for cx, cy in cells)
        return {'id': map_id, 'name': m.name, 'width': m.width, 'height': m.height,
                'lower': _b64(self.words[0]), 'upper': _b64(self.words[1]),
                'blocked': _b64(blocked), 'walls': _b64(walls), 'ground': _b64(ground), 'opaque': _b64(opaque)}


class Store:
    """ROM maps (decoded on demand, small LRU) and the objects folder."""

    def __init__(self, rom_path, objects_dir, keep=12):
        self.rom = l2maps.Rom(rom_path)
        self.objects_dir = os.path.abspath(objects_dir)
        self.lock = threading.RLock()
        self.maps = l2maps.list_maps(self.rom)
        self.by_id = {e['id']: e for e in self.maps}
        self.keep = keep
        self._entries = collections.OrderedDict()

    def entry(self, map_id):
        with self.lock:
            if map_id not in self.by_id:
                raise KeyError('unknown map %02X' % map_id)
            e = self._entries.pop(map_id, None)
            if e is None:
                e = MapEntry(l2maps.load_map(self.rom, map_id))
            self._entries[map_id] = e
            while len(self._entries) > self.keep:
                self._entries.popitem(last=False)
            return e

    def path(self, map_id):
        return os.path.join(self.objects_dir, 'map_%02X.txt' % map_id)

    def load(self, map_id):
        try:
            with open(self.path(map_id), encoding='utf-8', errors='replace') as f:
                text = f.read()
        except FileNotFoundError:
            return []
        e = self.by_id[map_id]
        return normalise(parse_objects(text), e['width'], e['height'])

    def save(self, map_id, objs):
        e = self.by_id[map_id]
        objs = normalise(objs, e['width'], e['height'])
        with self.lock:
            if objs:
                write_atomic(self.path(map_id), serialise(map_id, e['width'], e['height'], objs))
            elif os.path.exists(self.path(map_id)):
                os.unlink(self.path(map_id))
        return objs

    def counts(self):
        out = {}
        for e in self.maps:
            if os.path.exists(self.path(e['id'])):
                out[e['id']] = len(self.load(e['id']))
        return out

    def find_all(self, src_id, obj):
        """Copy obj (of map src_id) onto every other map where the owned layers show the
        same picture at an offset of whole cells on free tiles. Candidates by tile word,
        confirmed by comparing rendered pixels."""
        src = self.entry(src_id)
        stw = src.m.width * 2
        pairs = [(tx, ty, bit) for (tx, ty), m in sorted(obj['tiles'].items()) for bit in (LOWER, UPPER) if m & bit]
        if not pairs:
            return {}
        want = [src.words[bit - 1][ty * stw + tx] for tx, ty, bit in pairs]
        pix = [_tile_px(src.image(bit - 1), tx, ty) for tx, ty, bit in pairs]
        xs = [p[0] for p in pairs]
        ys = [p[1] for p in pairs]
        found = {}
        for e in self.maps:
            mid = e['id']
            if mid == src_id:
                continue
            try:
                tgt = self.entry(mid)
            except ValueError:
                continue
            tw, th = tgt.m.width * 2, tgt.m.height * 2
            existing = self.load(mid)
            occupied = {(tx, ty, bit) for o in existing for (tx, ty), m in o['tiles'].items()
                        for bit in (LOWER, UPPER) if m & bit}
            new = []
            for dcy in range(-(min(ys) // 2), (th - 1 - max(ys)) // 2 + 1):   # offsets in cells
                dy = dcy * 2
                for dcx in range(-(min(xs) // 2), (tw - 1 - max(xs)) // 2 + 1):
                    dx = dcx * 2
                    ok = True
                    for (tx, ty, bit), w in zip(pairs, want):
                        if tgt.words[bit - 1][(ty + dy) * tw + tx + dx] != w or (tx + dx, ty + dy, bit) in occupied:
                            ok = False
                            break
                    if not ok:
                        continue
                    if any(_tile_px(tgt.image(bit - 1), tx + dx, ty + dy) != p
                           for (tx, ty, bit), p in zip(pairs, pix)):
                        continue
                    occupied.update((tx + dx, ty + dy, bit) for tx, ty, bit in pairs)
                    new.append({'kind': obj['kind'], 'name': obj['name'], 'eave': obj.get('eave', 0),
                                'sink': obj.get('sink', 0),
                                'eaves': {tx + dx: rows for tx, rows in (obj.get('eaves') or {}).items()},
                                'tiles': {(tx + dx, ty + dy): m for (tx, ty), m in obj['tiles'].items()},
                                'foot': {(tx + dx, ty + dy) for tx, ty in obj['foot']}})
            if new:
                self.save(mid, existing + new)
                found['%02X' % mid] = len(new)
        return found


def _tile_px(img, tx, ty):
    return img.crop((tx * 8, ty * 8, tx * 8 + 8, ty * 8 + 8)).tobytes()


# --- HTTP --------------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    store = None
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):
        if os.environ.get('HD2D_EDITOR_LOG'):
            super().log_message(fmt, *args)

    def _send(self, code, body, ctype='application/json; charset=utf-8'):
        if not isinstance(body, bytes):
            body = json.dumps(body, ensure_ascii=False, separators=(',', ':')).encode('utf-8')
        self.send_response(code)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def _body(self):
        n = int(self.headers.get('Content-Length') or 0)
        if n > 64 << 20:
            raise ValueError('request too large')
        return json.loads(self.rfile.read(n) or b'{}')

    def _route(self, method):
        path = self.path.split('?', 1)[0]
        if method == 'GET' and path in STATIC_FILES:
            name = STATIC_FILES[path]
            with open(os.path.join(STATIC, name), 'rb') as f:
                return self._send(200, f.read(), CONTENT_TYPES[os.path.splitext(name)[1]])
        m = re.fullmatch(r'/api/(maps|map|objects|findall)(?:/([0-9A-Fa-f]{1,2})(?:/(lower|upper)\.png)?)?', path)
        if not m:
            return self._send(404, {'error': 'not found'})
        what, mid, png = m.group(1), m.group(2), m.group(3)
        st = self.store
        if what == 'maps' and method == 'GET' and mid is None:
            counts = st.counts()
            return self._send(200, {'rom': st.rom.title, 'maps': [
                dict(e, objects=counts.get(e['id'], 0)) for e in st.maps]})
        if mid is None:
            return self._send(404, {'error': 'map id missing'})
        mid = int(mid, 16)
        if mid not in st.by_id:
            return self._send(404, {'error': 'unknown map %02X' % mid})
        if what == 'map' and method == 'GET':
            with st.lock:
                e = st.entry(mid)
                if png:
                    return self._send(200, e.png(0 if png == 'lower' else 1), 'image/png')
                return self._send(200, e.info(mid))
        if what == 'objects' and method == 'GET' and not png:
            return self._send(200, {'objects': to_json(st.load(mid))})
        if what == 'objects' and method == 'PUT' and not png:
            objs = st.save(mid, from_json(self._body().get('objects', [])))
            return self._send(200, {'objects': to_json(objs)})
        if what == 'findall' and method == 'POST' and not png:
            obj = from_json([self._body().get('object', {})])[0]
            with st.lock:
                found = st.find_all(mid, obj)
            return self._send(200, {'found': found, 'total': sum(found.values())})
        return self._send(405, {'error': 'method not allowed'})

    def _handle(self, method):
        try:
            self._route(method)
        except (ValueError, KeyError, TypeError, IndexError) as ex:
            self._send(400, {'error': str(ex)})
        except OSError as ex:
            self._send(500, {'error': str(ex)})

    def do_GET(self):
        self._handle('GET')

    def do_PUT(self):
        self._handle('PUT')

    def do_POST(self):
        self._handle('POST')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--rom', required=True)
    ap.add_argument('--objects', required=True, help='folder with map_XX.txt files')
    ap.add_argument('--port', type=int, default=8777)
    args = ap.parse_args()
    Handler.store = Store(args.rom, args.objects)
    httpd = ThreadingHTTPServer(('127.0.0.1', args.port), Handler)
    print('HD-2D editor: http://127.0.0.1:%d/  (%d maps, objects in %s)'
          % (args.port, len(Handler.store.maps), Handler.store.objects_dir), flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
