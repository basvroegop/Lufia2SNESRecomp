"""Draw Lufia II field maps (towns, dungeons, castles, shrines) straight from the ROM.

    python3 l2maps.py list <rom>
    python3 l2maps.py render <rom> <map id hex> <out.png>      both layers composited

Python 3 stdlib + Pillow. Contains no ROM data: every table address and resource
number is read at run time from the game's own code, found by the instruction
patterns below (they match the USA image and the Dutch "LUFIA FOR DUTCH" release,
whose data banks and resource numbers differ). Addresses quoted are USA ones.

The loader, as established by disassembly (see Lufia2Decomp src/field/):

  $80:8E9D  resource N: 3-byte offset at table $A7:8000 + 3N, relative to the table;
            stream = u16 length, then LZ flag bytes (decode() below).
  $80:EAE7  map resource = map id + $3F (USA; Dutch $40) -> $7F:0000. Layout: byte 0 =
            section count, 6 header bytes, then per section u16 word, u8 width, u8 height,
            width*height u16 cells. Section 0 is drawn on BG2 (lower layer), section 1 on
            BG1 (upper layer). Cell word: bits 0-9 block, bits 10-15 flags.
            Block set = resource $CF:F72E[id] + $130 (Dutch $131), loaded after the map:
            "MC", u16 block count, u16 offset of a one-byte-per-block class table,
            8-byte name; at +16 four SNES tilemap words per block, column-major
            (top-left, bottom-left, top-right, bottom-right).
            $CF:F90E[id] != 0 selects a pair of bytes at $CF:F9FE + 2*that: their low
            nibbles add extra sections (resource $162+n) and an alternate block set
            ($166+n) for them; used for a third (BG3) layer, which this module ignores.
  $80:EF8E  characters = resource $CF:F81E[id] + $14B (Dutch $14C) -> VRAM word $4000,
            which is the character base of both BG1 and BG2 (BG12NBA = $44). High nibble
            of the second aux byte adds BG3 characters and moves the palette start.
  $80:F338  palette: $9B:(word at $CF:FAFA + 2*($CF:FA08[id]-1)) copied to CGRAM byte
            $30 (colour 24) onward, $100-$30 bytes; from colour 16 when BG3 characters
            were loaded. Colours 0-15 are the fixed field palette at $A6:FB0D ($83:B07A).
            Colour 0 is forced to black.
  $80:ED9C  collision grid built at load from section ($05AA = 2, i.e. section 1, the
            upper layer): class = block class table[block]; class & $F0 -> solid,
            class 8 and 9 -> solid too (other kinds of solid); cell flag bit 10 ($04 in the
            high byte) = wall on the cell's top edge, bit 11 ($08) = wall on its left edge.
            The step probes ($83:D8AB..D913) refuse entering a solid cell and crossing a wall.
  streaming (Lufia2Decomp field_scroll.c StreamMetatile): a cell with both bits 12 and 13
            set ($3000, "room hidden") is drawn as the block of cell 0; the game sets and
            clears those bits while you play. render() always draws the real block.
  $87:8016  names: word per map at +8*id, string at $87:8000 + word, NUL-terminated;
            byte $0A + u16: copy ((hi >> 4) + 2) chars from $87:8000 + (u16 & $FFF).
"""
import re
import sys

from PIL import Image

# Instruction patterns: hex bytes, '..' any byte, '@@@' long address, '##' word, '#' byte.
SIGNATURES = {
    'resources': 'A5 54 0A 65 54 AA 64 5D BF @@@',          # $80:8EA1  LDA table,x
    'map_base': '06 22 18 69 ## 85 54',                      # $80:EB21  ADC #map base
    'blockset': 'A6 24 BF @@@ 29 FF 00 18 69 ##',            # $80:EB89
    'tileset': '80 0B BF @@@ 29 FF 00 18 69 ## 85 54',       # $80:F039
    'aux': '7B BF @@@ F0 .. 0A AA BF @@@ 85 28',             # $80:EB4A
    'palette': '7B BF @@@ C2 20 3A 0A AA BF @@@ 8F',         # $80:F2D1
    'palette_bank': '8B 54 00 # AB 9C 20 03',                # $80:F350  MVN $00,bank
    'palette0': 'A2 ## A0 20 03 A9 1F 00 54 00 #',           # $83:B07A
    'names': 'AD AC 05 0A 0A 0A AA BF @@@ 8F',               # $80:C88D
}
MAP_COUNT = 240          # the per-map byte tables are 240 entries apart
FIRST_MAP = 2            # $00 world map (Mode 7), $01 sea floor: not field maps
CELL_BLOCK = 0x3ff
HIDDEN = 0x3000


def _pattern(sig):
    out = b''
    for t in sig.split():
        if t == '..':
            out += b'.'
        elif t[0] in '@#':
            out += b'(' + b'.' * {'@@@': 3, '##': 2, '#': 1}[t] + b')'
        else:
            out += re.escape(bytes([int(t, 16)]))
    return re.compile(out, re.S)


def decode(d, pos):
    """Resource stream ($80:8E9D): u16 length, flag bytes; tokens < $80 are literals
    that use no flag bit, others are a literal or a back reference by the next flag bit."""
    length = d[pos] | (d[pos + 1] << 8)
    pos += 2
    out = bytearray()
    while len(out) < length:
        flags = d[pos]
        pos += 1
        left = 8
        while left and len(out) < length:
            tok = d[pos]
            pos += 1
            if tok < 0x80:
                out.append(tok)
                continue
            ref = flags & 0x80
            flags = (flags << 1) & 0xff
            left -= 1
            if not ref:
                out.append(tok)
                continue
            second = d[pos]
            pos += 1
            offset = 0xf000 | (((tok << 8) | second) >> 4)
            if second & 0x0f:
                count = (second & 0x0f) + 2
            else:
                third = d[pos]
                pos += 1
                count = (third & 0x3f) + 3
                offset = ((offset << 2) | (third >> 6)) & 0xffff
            dist = 0x10000 - offset
            if dist > len(out):
                raise ValueError('bad back reference')
            for _ in range(count):
                out.append(out[-dist])
    return bytes(out[:length])


class Rom:
    """A Lufia II image (LoROM); a 512-byte copier header is skipped."""

    def __init__(self, path):
        d = open(path, 'rb').read()
        if len(d) % 0x8000 == 0x200:
            d = d[0x200:]
        self.d = d
        self.title = d[0x7fc0:0x7fd5].decode('ascii', 'replace').rstrip()
        self._res = {}
        self.layout = {}
        for key, sig in SIGNATURES.items():
            found = [m.groups() for m in _pattern(sig).finditer(d)]
            if len(found) != 1:
                raise ValueError('%s: code pattern %r found %d times' % (path, key, len(found)))
            vals = []
            for g in found[0]:
                vals.append(int.from_bytes(g, 'little'))
            self.layout[key] = vals

    @staticmethod
    def off(addr):
        return ((addr >> 16) & 0x7f) * 0x8000 + (addr & 0x7fff)

    def u8(self, addr):
        return self.d[self.off(addr)]

    def u16(self, addr):
        o = self.off(addr)
        return self.d[o] | (self.d[o + 1] << 8)

    def read(self, addr, n):
        o = self.off(addr)
        return self.d[o:o + n]

    def resource(self, rid):
        """Decompressed resource rid (cached)."""
        if rid not in self._res:
            table = self.off(self.layout['resources'][0])
            t = table + rid * 3
            rel = self.d[t] | (self.d[t + 1] << 8) | (self.d[t + 2] << 16)
            if table + rel + 2 >= len(self.d):
                raise ValueError('resource %#x outside the ROM' % rid)
            self._res[rid] = decode(self.d, table + rel)
        return self._res[rid]

    def map_name(self, map_id):
        table = self.layout['names'][0]
        base = table & 0xff8000
        return self._text(base, base + self.u16(table + map_id * 8), 0, 64)

    def _text(self, base, addr, depth, limit):
        out = ''
        o = self.off(addr)
        while len(out) < limit:
            b = self.d[o]
            if b == 0:
                break
            if b == 0x0a and depth < 8:
                w = self.d[o + 1] | (self.d[o + 2] << 8)
                out += self._text(base, base + (w & 0xfff), depth + 1, (w >> 12) + 2)
                o += 3
                continue
            out += chr(b) if 0x20 <= b < 0x7f else '?'
            o += 1
        return out


class FieldMap:
    """One field map: two layers of cells, its block set, characters and palette.

    Layer 0 = lower layer = BG2 (map section 0); layer 1 = upper layer = BG1 (section 1,
    also the collision layer). Coordinates: cx, cy in 16x16 cells, tx, ty in 8x8 tiles."""

    def __init__(self, rom, map_id):
        if not FIRST_MAP <= map_id < MAP_COUNT:
            raise ValueError('map %#x is not a field map' % map_id)
        lay = rom.layout
        self.id = map_id
        self.name = rom.map_name(map_id)
        data = rom.resource(lay['map_base'][0] + map_id)
        if data[0] < 2:
            raise ValueError('map %#x has %d sections' % (map_id, data[0]))
        at, self.cells, dims = 6, [], []
        for _ in range(2):
            w, h = data[at + 2], data[at + 3]
            n = w * h
            if not n or at + 4 + n * 2 > len(data):
                raise ValueError('map %#x: bad section' % map_id)
            raw = data[at + 4:at + 4 + n * 2]
            self.cells.append([raw[i] | (raw[i + 1] << 8) for i in range(0, n * 2, 2)])
            dims.append((w, h))
            at += 4 + n * 2
        if dims[0] != dims[1]:
            raise ValueError('map %#x: layers differ in size' % map_id)
        self.width, self.height = dims[1]
        table, base = lay['blockset']
        bs = rom.resource(base + rom.u8(table + map_id))
        if bs[:2] != b'MC':
            raise ValueError('map %#x: no block set' % map_id)
        self.block_count = bs[2] | (bs[3] << 8)
        cls = bs[4] | (bs[5] << 8)
        self.blockset_name = bs[8:16].split(b'\0')[0].decode('ascii', 'replace')
        self.blocks = [tuple(bs[16 + b * 8 + k * 2] | (bs[17 + b * 8 + k * 2] << 8) for k in range(4))
                       for b in range(self.block_count)]
        self.classes = bs[cls:cls + self.block_count]
        table, base = lay['tileset']
        self.chars = rom.resource(base + rom.u8(table + map_id))
        aux_table, aux_bytes = lay['aux']
        aux = rom.u8(aux_table + map_id)
        self.aux = (rom.u8(aux_bytes + aux * 2), rom.u8(aux_bytes + aux * 2 + 1)) if aux else (0, 0)
        skip = 0x20 if self.aux[1] >> 4 else 0x30
        index_table, pal_table = lay['palette']
        index = rom.u8(index_table + map_id)
        if not index:
            raise ValueError('map %#x has no palette' % map_id)
        src = (lay['palette_bank'][0] << 16) | rom.u16(pal_table + (index - 1) * 2)
        cg = [0] * 128
        p0 = (lay['palette0'][1] << 16) | lay['palette0'][0]
        for i in range(16):
            cg[i] = rom.u16(p0 + i * 2)
        for i in range((0x100 - skip) // 2):
            cg[skip // 2 + i] = rom.u16(src + i * 2)
        cg[0] = 0
        self.cgram = [c & 0x7fff for c in cg]
        self._rgb = [((c & 31) * 255 // 31, ((c >> 5) & 31) * 255 // 31, ((c >> 10) & 31) * 255 // 31)
                     for c in self.cgram]
        self._tile_cache = {}
        self._block_cache = {}

    # --- cells -------------------------------------------------------------------
    def word(self, layer, cx, cy):
        """Raw 16-bit cell word as stored in the ROM."""
        return self.cells[layer][cy * self.width + cx]

    def block(self, layer, cx, cy):
        """Block number (0-1023) of a cell; layer 0 = lower/BG2, 1 = upper/BG1."""
        return self.word(layer, cx, cy) & CELL_BLOCK

    def cell_flags(self, cx, cy):
        """High 6 bits of both cell words, raw: bits 10-15 = upper (BG1, collision) layer's
        bits 10-15, bits 2-7 = lower (BG2) layer's bits 10-15. Upper layer meanings:
        $0400 wall on top edge, $0800 wall on left edge, $1000/$2000 room marks
        ($3000 = hidden; normally 0 in the ROM, rewritten by the game while playing),
        $4000/$8000 not identified. The lower layer's bits are almost always 0."""
        return (self.word(1, cx, cy) & 0xfc00) | ((self.word(0, cx, cy) >> 8) & 0xfc)

    def block_class(self, cx, cy):
        """Class byte of the upper-layer block (the block set's per-block table)."""
        b = self.block(1, cx, cy)
        return self.classes[b] if b < len(self.classes) else 0

    def blocked(self, cx, cy):
        """True if the game's collision grid marks the cell solid: the upper layer's block
        class has a high nibble, or is 8 or 9 ($80:ED9C). Exact for that rule, but most
        maps (all towns checked) mark no solid cells at all: they fence areas with edge
        walls instead, see walls() and regions(). Actors, chests and event changes at
        run time are not included."""
        c = self.block_class(cx, cy)
        return bool(c & 0xf0) or c in (8, 9)

    def walls(self, cx, cy):
        """Set of edges of the cell that cannot be crossed: 'top'/'left' from this cell's
        flags, 'bottom'/'right' from the neighbour's top/left wall."""
        out = set()
        f = self.word(1, cx, cy)
        if f & 0x0400:
            out.add('top')
        if f & 0x0800:
            out.add('left')
        if cy + 1 < self.height and self.word(1, cx, cy + 1) & 0x0400:
            out.add('bottom')
        if cx + 1 < self.width and self.word(1, cx + 1, cy) & 0x0800:
            out.add('right')
        return out

    def regions(self):
        """Per-cell region number (list, index cy*width+cx): cells joined by steps the
        game allows (no wall on the shared edge, neither cell solid); -1 for solid cells.
        Towns are drawn as wall outlines rather than solid cells, so the walkable area is
        the region(s) containing streets and floors; forests, roofs and building
        interiors come out as other regions. Which ones are walkable needs a seed (e.g.
        a known standing cell); the ROM data alone does not say."""
        w, h = self.width, self.height
        top = [bool(c & 0x0400) for c in self.cells[1]]
        left = [bool(c & 0x0800) for c in self.cells[1]]
        solid = [self.blocked(i % w, i // w) for i in range(w * h)]
        out = [-1] * (w * h)
        n = 0
        for start in range(w * h):
            if solid[start] or out[start] >= 0:
                continue
            out[start] = n
            todo = [start]
            while todo:
                i = todo.pop()
                x, y = i % w, i // w
                for j, ok in ((i - 1, x > 0 and not left[i]), (i + 1, x + 1 < w and not left[i + 1]),
                              (i - w, y > 0 and not top[i]), (i + w, y + 1 < h and not top[i + w])):
                    if ok and not solid[j] and out[j] < 0:
                        out[j] = n
                        todo.append(j)
            n += 1
        return out

    def tile(self, layer, tx, ty):
        """SNES tilemap word (bits 0-9 char, 10-12 palette, 13 priority, 14 h-flip, 15
        v-flip) of the 8x8 map tile (tx, ty); 0 for a block number past the block set."""
        b = self.block(layer, tx >> 1, ty >> 1)
        if b >= self.block_count:
            return 0
        return self.blocks[b][((tx & 1) << 1) | (ty & 1)]

    # --- pictures ------------------------------------------------------------------
    def _tile_image(self, word):
        """RGBA 8x8 picture of a tilemap word; colour index 0 transparent."""
        key = word & 0xdfff
        im = self._tile_cache.get(key)
        if im is None:
            ch, pal = word & 0x3ff, (word >> 10) & 7
            data = self.chars[ch * 32:ch * 32 + 32]
            px = bytearray(64)
            if len(data) == 32:
                for y in range(8):
                    b0, b1, b2, b3 = data[y * 2], data[y * 2 + 1], data[16 + y * 2], data[17 + y * 2]
                    for x in range(8):
                        s = 7 - x
                        px[y * 8 + x] = ((b0 >> s) & 1) | (((b1 >> s) & 1) << 1) | \
                            (((b2 >> s) & 1) << 2) | (((b3 >> s) & 1) << 3)
            p = Image.frombytes('P', (8, 8), bytes(px))
            flat = []
            for c in self._rgb[pal * 16:pal * 16 + 16]:
                flat.extend(c)
            p.putpalette(flat)
            p.info['transparency'] = 0
            im = p.convert('RGBA')
            if word & 0x4000:
                im = im.transpose(Image.FLIP_LEFT_RIGHT)
            if word & 0x8000:
                im = im.transpose(Image.FLIP_TOP_BOTTOM)
            self._tile_cache[key] = im
        return im

    def block_image(self, b):
        """(RGBA 16x16, 'L' 16x16 priority mask) of block b, cached."""
        got = self._block_cache.get(b)
        if got is None:
            im = Image.new('RGBA', (16, 16), (0, 0, 0, 0))
            pri = Image.new('L', (16, 16), 0)
            if b < self.block_count:
                for k, w in enumerate(self.blocks[b]):
                    pos = ((k >> 1) * 8, (k & 1) * 8)
                    im.paste(self._tile_image(w), pos)
                    if w & 0x2000:
                        pri.paste(255, pos + (pos[0] + 8, pos[1] + 8))
            got = self._block_cache[b] = (im, pri)
        return got

    def render(self, layer):
        """RGBA picture of one layer, width*16 x height*16. Layer 0 (lower, BG2) is opaque
        over the backdrop colour 0; layer 1 (upper, BG1) is transparent where colour 0."""
        W, H = self.width * 16, self.height * 16
        back = self._rgb[0] + (255,) if layer == 0 else (0, 0, 0, 0)
        out = Image.new('RGBA', (W, H), back)
        cells = self.cells[layer]
        for cy in range(self.height):
            row = cy * self.width
            for cx in range(self.width):
                im = self.block_image(cells[row + cx] & CELL_BLOCK)[0]
                if layer == 0:
                    out.alpha_composite(im, (cx * 16, cy * 16))
                else:
                    out.paste(im, (cx * 16, cy * 16))
        return out

    def priority_mask(self, layer):
        """'L' picture, same size as render(): 255 on 8x8 tiles of this layer whose
        tilemap word has the priority bit (drawn over sprites), else 0."""
        out = Image.new('L', (self.width * 16, self.height * 16), 0)
        cells = self.cells[layer]
        for cy in range(self.height):
            for cx in range(self.width):
                out.paste(self.block_image(cells[cy * self.width + cx] & CELL_BLOCK)[1], (cx * 16, cy * 16))
        return out

    def composite(self):
        """Both layers as the PPU stacks them in Mode 1 without sprites: BG2 low, BG1 low,
        BG2 high, BG1 high."""
        lo, hi = self.render(0), self.render(1)
        m0, m1 = self.priority_mask(0), self.priority_mask(1)
        out = Image.new('RGBA', lo.size, self._rgb[0] + (255,))
        blank = Image.new('RGBA', lo.size, (0, 0, 0, 0))
        out.alpha_composite(Image.composite(blank, lo, m0))
        out.alpha_composite(Image.composite(blank, hi, m1))
        out.alpha_composite(Image.composite(lo, blank, m0))
        out.alpha_composite(Image.composite(hi, blank, m1))
        return out


def load_map(rom, map_id):
    """FieldMap for map_id; ValueError if it cannot be decoded."""
    try:
        return FieldMap(rom, map_id)
    except (IndexError, KeyError) as ex:
        raise ValueError('map %#x: %s' % (map_id, ex))


def list_maps(rom):
    """[{'id', 'name', 'width', 'height'}] of every map that decodes."""
    out = []
    for i in range(FIRST_MAP, MAP_COUNT):
        try:
            m = load_map(rom, i)
        except ValueError:
            continue
        out.append({'id': i, 'name': m.name, 'width': m.width, 'height': m.height})
    return out


def main(argv):
    if len(argv) >= 3 and argv[1] == 'list':
        rom = Rom(argv[2])
        print(rom.title)
        for e in list_maps(rom):
            print('%02X %3dx%-3d %s' % (e['id'], e['width'], e['height'], e['name']))
    elif len(argv) >= 5 and argv[1] == 'render':
        rom = Rom(argv[2])
        try:
            m = load_map(rom, int(argv[3], 16))
        except ValueError as ex:
            print(ex, file=sys.stderr)
            return 1
        m.composite().save(argv[4])
    else:
        print(__doc__.split('\n\n')[0])
        return 2
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
