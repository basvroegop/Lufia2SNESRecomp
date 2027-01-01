/* Makes the scene of a map from its model and the ROM.
 *
 * The file: "L2M1", the size of its contents and their CRC-32, then the
 * contents deflated. Numbers are little-endian.
 *
 *   u32 version (1), map number, tiles wide, tiles high, CRC-32 of the layout
 *   from version 2 on: u32 count, and as many pastes of six u16 (first tile
 *     column, last, first row, last, the column and row they are copied
 *     from): the map as the game changes it with its own stock of tiles
 *   version 3 is as 2, of a map without its upper layer, which is all water
 *     that the game lays over the scene (Lufia2Hd2dField's `veil`)
 *   for each of the scene's eight pictures: a byte a tile (RECIPE_*), then
 *     for the copies the tile copied (u16), for the cut-outs their pixels
 *     (64 bits), for the rest a count and as many parts: from what (FROM_*),
 *     a number (u16) and the pixels taken from it (64 bits)
 *   the mesh: vertices, different ones (u32), their ten words as differences
 *     and for each vertex which it is; words lie column by column, in four
 *     planes of bytes
 *   the scene's bytes after its tile words, but in CUT1 the place on the map
 *     where a word stands instead of the word
 *
 * Pixels are counted from the top left, bit 0 of the first byte first. */
#include "lufia2_hd2d_model.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lufia2_resource.h"

enum {
    PICTURES = 8,
    TILE_PIXELS = 64,
    VERTEX_WORDS = 10,
    MAX_CONTENTS = 256 * 1024 * 1024,
    MAX_VERTICES = 8 * 1024 * 1024,
    /* Colours a map's tiles can have. */
    COLOURS = 128,
    NO_TILE = 0xffff,
    TILE_PRIORITY = 0x2000,
};

enum { RECIPE_EMPTY, RECIPE_OWN, RECIPE_COPY, RECIPE_CUT, RECIPE_PARTS };

/* A tile of the lower or the upper layer, the upper over the lower one, the
 * whole picture as the PPU stacks it; a tile by its tilemap word; a colour
 * of the palette; the tile that stands there without a recipe. */
enum {
    FROM_LOWER, FROM_UPPER, FROM_BOTH, FROM_WHOLE, FROM_WORD, FROM_COLOUR,
    FROM_OWN,
};

/* Where the ROM keeps its maps ($80:EAE7 and what follows it). */
enum {
    MAP_RESOURCE = 0x3f,
    BLOCK_RESOURCE = 0x130,
    TILE_RESOURCE = 0x14b,
    FIRST_MAP = 2,
    MAP_COUNT = 240,
};
#define BLOCK_SETS 0xcff72eu
#define TILE_SETS 0xcff81eu
#define MORE_SETS 0xcff90eu
#define MORE_BYTES 0xcff9feu
#define PALETTE_SETS 0xcffa08u
#define PALETTE_TABLE 0xcffafau
#define PALETTE_BANK 0x9b0000u
#define FIELD_PALETTE 0xa6fb0du

/* From the stb_image of the platform. */
extern int stbi_zlib_decode_noheader_buffer(char *output, int capacity,
                                            const char *input, int size);

static const uint8_t *s_rom;
static size_t s_rom_size;

typedef struct Map {
    unsigned wide, high;         /* in tiles */
    uint16_t *words;             /* the lower layer's tiles, then the upper's */
    Lufia2ResourceView chars;
    uint32_t colour[COLOURS];    /* RGBA in memory */
    uint32_t layout;
} Map;

typedef struct Input {
    const uint8_t *at, *end;
} Input;

void Lufia2Hd2dModelSetRom(const uint8_t *rom, size_t size) {
    s_rom = rom;
    s_rom_size = size;
}

static unsigned Get16(const uint8_t *p) {
    return p[0] | (unsigned)p[1] << 8;
}

static uint32_t Get32(const uint8_t *p) {
    return Get16(p) | (uint32_t)Get16(p + 2) << 16;
}

static uint8_t *Put32(uint8_t *p, uint32_t value) {
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(value >> 8 * i);
    return p + 4;
}

static uint32_t Crc32(uint32_t crc, const uint8_t *data, size_t size) {
    static const uint32_t kNibble[16] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu,
    };
    crc = ~crc;
    while (size--) {
        crc ^= *data++;
        crc = crc >> 4 ^ kNibble[crc & 15u];
        crc = crc >> 4 ^ kNibble[crc & 15u];
    }
    return ~crc;
}

/* The next `size` bytes, or NULL. */
static const uint8_t *Take(Input *in, size_t size) {
    if (size > (size_t)(in->end - in->at))
        return NULL;
    const uint8_t *p = in->at;
    in->at += size;
    return p;
}

/* ---- the map in the ROM ---------------------------------------------- */

static bool RomRead(uint32_t address, uint8_t *out, size_t size) {
    const size_t at = (size_t)((address >> 16) & 0x7fu) * 0x8000u +
                      (address & 0x7fffu);
    if (!s_rom || at > s_rom_size || size > s_rom_size - at)
        return false;
    memcpy(out, s_rom + at, size);
    return true;
}

static uint32_t Colour(unsigned bgr) {
    const uint32_t r = (bgr & 31u) * 255u / 31u;
    const uint32_t g = (bgr >> 5 & 31u) * 255u / 31u;
    const uint32_t b = (bgr >> 10 & 31u) * 255u / 31u;
    uint32_t rgba;
    const uint8_t bytes[4] = {(uint8_t)r, (uint8_t)g, (uint8_t)b, 255};
    memcpy(&rgba, bytes, 4);
    return rgba;
}

static bool ReadPalette(Map *map, unsigned map_id) {
    uint8_t more, extra[2] = {0, 0}, set, at[2], raw[256];
    if (!RomRead(MORE_SETS + map_id, &more, 1) ||
        (more && !RomRead(MORE_BYTES + more * 2u, extra, 2)) ||
        !RomRead(PALETTE_SETS + map_id, &set, 1) || !set ||
        !RomRead(PALETTE_TABLE + (set - 1u) * 2u, at, 2))
        return false;
    const unsigned first = extra[1] >> 4 ? 16u : 24u;
    memset(raw, 0, sizeof raw);
    if (!RomRead(FIELD_PALETTE, raw, 32) ||
        !RomRead(PALETTE_BANK | Get16(at), raw + first * 2u,
                 (COLOURS - first) * 2u))
        return false;
    raw[0] = raw[1] = 0;
    for (unsigned i = 0; i < COLOURS; i++)
        map->colour[i] = Colour(Get16(raw + i * 2u));
    return true;
}

static void FreeMap(Map *map) {
    free(map->words);
    Lufia2ResourceDestroy(&map->chars);
}

static bool ReadMap(Map *map, unsigned map_id) {
    Lufia2ResourceView cells = {0}, blocks = {0};
    uint8_t set;
    memset(map, 0, sizeof *map);
    bool ok = map_id >= FIRST_MAP && map_id < MAP_COUNT && s_rom &&
              Lufia2ResourceExtract(s_rom, s_rom_size, MAP_RESOURCE + map_id,
                                    &cells) &&
              RomRead(BLOCK_SETS + map_id, &set, 1) &&
              Lufia2ResourceExtract(s_rom, s_rom_size, BLOCK_RESOURCE + set,
                                    &blocks) &&
              RomRead(TILE_SETS + map_id, &set, 1) &&
              Lufia2ResourceExtract(s_rom, s_rom_size, TILE_RESOURCE + set,
                                    &map->chars) &&
              ReadPalette(map, map_id) && cells.size > 10u &&
              cells.data[0] >= 2 && blocks.size >= 16u &&
              blocks.data[0] == 'M' && blocks.data[1] == 'C';
    const unsigned count = ok ? Get16(blocks.data + 2) : 0;
    ok = ok && 16u + (size_t)count * 8u <= blocks.size;
    const unsigned wide = ok ? cells.data[8] : 0;
    const unsigned high = ok ? cells.data[9] : 0;
    const size_t n = (size_t)wide * high;
    /* Two sections, each a word, its size and its cells. */
    ok = ok && n && 6u + 2u * (4u + n * 2u) <= cells.size &&
         cells.data[12u + n * 2u] == wide && cells.data[13u + n * 2u] == high;
    if (ok)
        map->words = (uint16_t *)malloc(n * 4u * 2u * sizeof(uint16_t));
    ok = ok && map->words;
    if (ok) {
        const uint8_t size[4] = {(uint8_t)wide, 0, (uint8_t)high, 0};
        uint32_t crc = Crc32(0, size, 4);
        map->wide = wide * 2u;
        map->high = high * 2u;
        for (unsigned layer = 0; layer < 2; layer++) {
            const uint8_t *cell = cells.data + 10u + layer * (4u + n * 2u);
            uint16_t *words = map->words + layer * n * 4u;
            for (size_t i = 0; i < n; i++) {
                const unsigned block = Get16(cell + i * 2u) & 0x3ffu;
                const uint8_t number[2] = {(uint8_t)block,
                                           (uint8_t)(block >> 8)};
                crc = Crc32(crc, number, 2);
                for (unsigned k = 0; k < 4; k++) {
                    const size_t tx = i % wide * 2u + (k >> 1);
                    const size_t ty = i / wide * 2u + (k & 1u);
                    words[ty * map->wide + tx] = (uint16_t)(block < count
                        ? Get16(blocks.data + 16u + block * 8u + k * 2u)
                        : NO_TILE);
                }
            }
        }
        map->layout = Crc32(crc, blocks.data + 16, (size_t)count * 8u);
    }
    Lufia2ResourceDestroy(&cells);
    Lufia2ResourceDestroy(&blocks);
    if (!ok)
        FreeMap(map);
    return ok;
}

/* Copies tiles over others in both layers, as the game does (a lake that ran
 * dry). The layout's CRC is that of the map before it. */
static bool PasteTiles(Map *map, const uint8_t *paste) {
    const unsigned x0 = Get16(paste), x1 = Get16(paste + 2);
    const unsigned y0 = Get16(paste + 4), y1 = Get16(paste + 6);
    const unsigned sx = Get16(paste + 8), sy = Get16(paste + 10);
    if (x0 > x1 || y0 > y1 || x1 >= map->wide || y1 >= map->high ||
        sx + (x1 - x0) >= map->wide || sy + (y1 - y0) >= map->high)
        return false;
    for (unsigned layer = 0; layer < 2; layer++) {
        uint16_t *words =
            map->words + (size_t)layer * map->wide * map->high;
        for (unsigned y = 0; y <= y1 - y0; y++)
            memmove(words + (size_t)(y0 + y) * map->wide + x0,
                    words + (size_t)(sy + y) * map->wide + sx,
                    (x1 - x0 + 1u) * sizeof *words);
    }
    return true;
}

/* ---- its pictures ---------------------------------------------------- */

typedef struct Pictures {
    const Map *map;
    size_t wide;                 /* in pixels */
    uint32_t *base[4];           /* FROM_LOWER .. FROM_WHOLE */
    uint32_t *made[PICTURES];
    uint32_t *own;               /* the picture without recipes */
} Pictures;

static uint32_t *TileAt(const Pictures *p, uint32_t *picture, size_t tile) {
    return picture + tile / p->map->wide * 8u * p->wide +
           tile % p->map->wide * 8u;
}

/* A tile by its tilemap word, see-through where its colour is 0. */
static void DrawWord(const Map *map, unsigned word, uint32_t out[TILE_PIXELS]) {
    memset(out, 0, TILE_PIXELS * sizeof *out);
    const size_t at = (word & 0x3ffu) * 32u;
    if (word == NO_TILE || at + 32u > map->chars.size)
        return;
    const uint8_t *bits = map->chars.data + at;
    const uint32_t *colour = map->colour + (word >> 10 & 7u) * 16u;
    for (unsigned y = 0; y < 8; y++) {
        const uint8_t *row = bits + (word & 0x8000u ? 7u - y : y) * 2u;
        for (unsigned x = 0; x < 8; x++) {
            const unsigned s = word & 0x4000u ? x : 7u - x;
            const unsigned c = (row[0] >> s & 1u) | (row[1] >> s & 1u) << 1 |
                               (row[16] >> s & 1u) << 2 |
                               (row[17] >> s & 1u) << 3;
            if (c)
                out[y * 8u + x] = colour[c];
        }
    }
}

static void DrawBases(Pictures *p) {
    const Map *map = p->map;
    const size_t tiles = (size_t)map->wide * map->high;
    const uint32_t black = map->colour[0];
    for (size_t t = 0; t < tiles; t++) {
        const unsigned lower = map->words[t], upper = map->words[tiles + t];
        const bool lower_first = lower != NO_TILE && lower & TILE_PRIORITY;
        const bool upper_first = upper != NO_TILE && upper & TILE_PRIORITY;
        uint32_t lo[TILE_PIXELS], up[TILE_PIXELS], *to[4];
        DrawWord(map, lower, lo);
        DrawWord(map, upper, up);
        for (int k = 0; k < 4; k++)
            to[k] = TileAt(p, p->base[k], t);
        for (unsigned y = 0; y < 8; y++)
            for (unsigned x = 0; x < 8; x++) {
                const uint32_t l = lo[y * 8u + x], u = up[y * 8u + x];
                const size_t i = y * p->wide + x;
                to[FROM_LOWER][i] = l;
                to[FROM_UPPER][i] = u;
                to[FROM_BOTH][i] = u ? u : l;
                /* The lower layer lies on the backdrop: with priority all
                 * of it goes over the upper one. */
                to[FROM_WHOLE][i] = u && (upper_first || !lower_first) ? u
                                    : l ? l : black;
            }
    }
}

/* A picture in which each see-through pixel takes the colour of one drawn
 * beside it, four steps out. */
static void Grow(const uint32_t *from, uint32_t *to, uint32_t *before,
                 size_t wide, size_t high) {
    memcpy(to, from, wide * high * sizeof *to);
    for (int step = 0; step < 4; step++) {
        memcpy(before, to, wide * high * sizeof *to);
        for (size_t y = 0; y < high; y++) {
            const uint32_t *row = before + y * wide;
            const uint32_t *above = before + (y ? y - 1u : high - 1u) * wide;
            const uint32_t *below = before + (y + 1u < high ? y + 1u : 0) * wide;
            for (size_t x = 0; x < wide; x++) {
                if (row[x])
                    continue;
                uint32_t c = row[x ? x - 1u : wide - 1u];
                if (!c) c = row[x + 1u < wide ? x + 1u : 0];
                if (!c) c = above[x];
                if (!c) c = below[x];
                to[y * wide + x] = c;
            }
        }
    }
}

static void Paint(const Pictures *p, uint32_t *to, const uint32_t *from,
                  size_t stride, const uint8_t bits[8]) {
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++)
            if (bits[y] >> x & 1u)
                to[y * p->wide + x] = from[y * stride + x];
}

static const uint8_t kAllPixels[8] = {255, 255, 255, 255, 255, 255, 255, 255};

static bool PaintPart(Pictures *p, uint32_t *to, const uint8_t *part) {
    const size_t tiles = (size_t)p->map->wide * p->map->high;
    const unsigned from = part[0], number = Get16(part + 1);
    uint32_t tile[TILE_PIXELS];
    if (from == FROM_WORD) {
        DrawWord(p->map, number, tile);
    } else if (from == FROM_COLOUR && number < COLOURS) {
        for (int i = 0; i < TILE_PIXELS; i++)
            tile[i] = p->map->colour[number];
    } else if ((from <= FROM_WHOLE || from == FROM_OWN) && number < tiles) {
        uint32_t *picture = from == FROM_OWN ? p->own : p->base[from];
        Paint(p, to, TileAt(p, picture, number), p->wide, part + 3);
        return true;
    } else {
        return false;
    }
    Paint(p, to, tile, 8, part + 3);
    return true;
}

/* Makes picture `k`: the ground, what stands in the lower, in the upper and
 * in both layers, the whole map, then the three of what stands once more,
 * grown. */
static bool MakePicture(Pictures *p, unsigned k, Input *in, uint32_t *spare) {
    const size_t tiles = (size_t)p->map->wide * p->map->high;
    const size_t pixels = tiles * TILE_PIXELS;
    if (k == 0) {
        for (size_t i = 0; i < pixels; i++)
            p->own[i] = p->base[FROM_LOWER][i] ? p->base[FROM_LOWER][i]
                                               : p->map->colour[0];
    } else if (k < 5) {
        memcpy(p->own, p->base[k - 1u], pixels * sizeof *p->own);
    } else {
        Grow(p->made[k - 4u], p->own, spare, p->wide, pixels / p->wide);
    }
    const uint8_t *recipe = Take(in, tiles);
    if (!recipe)
        return false;
    size_t count[5] = {0};
    for (size_t t = 0; t < tiles; t++) {
        if (recipe[t] > RECIPE_PARTS)
            return false;
        count[recipe[t]]++;
    }
    const uint8_t *copies = Take(in, count[RECIPE_COPY] * 2u);
    const uint8_t *cuts = copies ? Take(in, count[RECIPE_CUT] * 8u) : NULL;
    if (!cuts)
        return false;
    memset(p->made[k], 0, pixels * sizeof *p->own);
    for (size_t t = 0; t < tiles; t++) {
        uint32_t *to = TileAt(p, p->made[k], t);
        size_t from = t;
        const uint8_t *bits = kAllPixels;
        switch (recipe[t]) {
        case RECIPE_EMPTY:
            continue;
        case RECIPE_COPY:
            from = Get16(copies);
            copies += 2;
            if (from >= tiles)
                return false;
            break;
        case RECIPE_CUT:
            bits = cuts;
            cuts += 8;
            break;
        case RECIPE_PARTS: {
            const uint8_t *parts = Take(in, 1);
            const unsigned n = parts ? *parts : 0;
            parts = Take(in, n * 11u);
            if (!parts)
                return false;
            for (unsigned i = 0; i < n; i++)
                if (!PaintPart(p, to, parts + i * 11u))
                    return false;
            continue;
        }
        }
        Paint(p, to, TileAt(p, p->own, from), p->wide, bits);
    }
    return true;
}

/* ---- the scene ------------------------------------------------------- */

/* Word `i` of `count` that lie in four planes of bytes. */
static uint32_t Planed(const uint8_t *planes, size_t count, size_t i) {
    return planes[i] | (uint32_t)planes[count + i] << 8 |
           (uint32_t)planes[count * 2u + i] << 16 |
           (uint32_t)planes[count * 3u + i] << 24;
}

/* Writes the mesh's vertices; false for a damaged one. */
static bool MakeMesh(uint8_t *out, Input *in, uint32_t vertices,
                     uint32_t different) {
    const uint8_t *words =
        Take(in, (size_t)different * VERTEX_WORDS * 4u);
    const uint8_t *back = words ? Take(in, (size_t)vertices * 4u) : NULL;
    uint32_t *table = (uint32_t *)malloc((size_t)different * VERTEX_WORDS * 4u);
    bool ok = back && table;
    for (unsigned c = 0; ok && c < VERTEX_WORDS; c++) {
        uint32_t value = 0;
        for (uint32_t i = 0; i < different; i++) {
            value += Planed(words + (size_t)different * 4u * c, different, i);
            table[(size_t)i * VERTEX_WORDS + c] = value;
        }
    }
    uint32_t next = 0;
    for (uint32_t i = 0; ok && i < vertices; i++) {
        const uint32_t which = next - Planed(back, vertices, i);
        ok = which < different && which <= next;
        if (!ok)
            break;
        for (unsigned c = 0; c < VERTEX_WORDS; c++)
            out = Put32(out, table[(size_t)which * VERTEX_WORDS + c]);
        if (which == next)
            next++;
    }
    free(table);
    return ok;
}

/* What follows the tile words: as it is, but for the words in CUT1. */
static bool MakeRest(uint8_t *out, Input *in, const Map *map) {
    const size_t tiles = (size_t)map->wide * map->high;
    const uint8_t *drawn = Take(in, tiles);
    if (!drawn)
        return false;
    memcpy(out, drawn, tiles);
    out += tiles;
    while (in->at < in->end) {
        static const struct { char tag[5]; uint8_t size; } kChunk[] = {
            {"STD1", 10}, {"CST1", 40}, {"DOR1", 16}, {"FIR1", 8},
            {"BND1", 4}, {"CUT1", 16}, {"UPR1", 8},
            {"FLD1", 20}, {"BRG1", 10}, {"RND1", 24},
        };
        const uint8_t *head = Take(in, 8);
        size_t size = 0;
        for (size_t i = 0; head && i < sizeof kChunk / sizeof *kChunk; i++)
            if (!memcmp(head, kChunk[i].tag, 4))
                size = kChunk[i].size;
        const uint32_t count = size ? Get32(head + 4) : 0;
        const uint8_t *data =
            size && count <= MAX_VERTICES ? Take(in, count * size) : NULL;
        if (!data)
            return false;
        memcpy(out, head, 8);
        memcpy(out + 8, data, count * size);
        out += 8;
        if (!memcmp(head, "CUT1", 4))
            for (uint32_t i = 0; i < count; i++)
                for (unsigned layer = 0; layer < 2; layer++) {
                    uint8_t *word = out + i * size + 4u + layer * 2u;
                    const unsigned tile = Get16(word);
                    if (tile >= tiles)
                        return false;
                    const unsigned value = map->words[layer * tiles + tile];
                    word[0] = (uint8_t)value;
                    word[1] = (uint8_t)(value >> 8);
                }
        out += count * size;
    }
    return true;
}

static uint8_t *MakeScene(const Map *map, unsigned map_id, Input in,
                          size_t *scene_size) {
    const size_t tiles = (size_t)map->wide * map->high;
    const size_t bytes = tiles * TILE_PIXELS * 4u;
    Pictures p = {.map = map, .wide = map->wide * 8u};
    /* Eight pictures, the four of the map, one without recipes, one spare. */
    uint32_t *room = (uint32_t *)malloc(bytes * (PICTURES + 6u));
    if (!room)
        return NULL;
    for (unsigned k = 0; k < PICTURES; k++)
        p.made[k] = room + tiles * TILE_PIXELS * k;
    for (unsigned k = 0; k < 4; k++)
        p.base[k] = room + tiles * TILE_PIXELS * (PICTURES + k);
    p.own = room + tiles * TILE_PIXELS * (PICTURES + 4u);
    DrawBases(&p);
    bool ok = true;
    for (unsigned k = 0; ok && k < PICTURES; k++)
        ok = MakePicture(&p, k, &in, room + tiles * TILE_PIXELS *
                                                (PICTURES + 5u));
    const uint8_t *counts = ok ? Take(&in, 8) : NULL;
    const uint32_t vertices = counts ? Get32(counts) : 0;
    const uint32_t different = counts ? Get32(counts + 4) : 0;
    ok = vertices && vertices <= MAX_VERTICES && different &&
         different <= vertices &&
         (size_t)(in.end - in.at) >=
             ((size_t)different * VERTEX_WORDS + vertices) * 4u;
    const size_t mesh = (size_t)vertices * VERTEX_WORDS * 4u;
    const size_t rest = ok ? (size_t)(in.end - in.at) -
        ((size_t)different * VERTEX_WORDS + vertices) * 4u : 0;
    const size_t total = 24u + PICTURES * (8u + bytes) + 4u + mesh + 12u +
                         tiles * 4u + rest;
    uint8_t *scene = ok ? (uint8_t *)malloc(total) : NULL;
    if (scene) {
        uint8_t *out = scene;
        memcpy(out, "L2T3", 4);
        out = Put32(out + 4, 1);
        out = Put32(out, map_id);
        out = Put32(out, map->wide);
        out = Put32(out, map->high);
        out = Put32(out, PICTURES);
        for (unsigned k = 0; k < PICTURES; k++) {
            out = Put32(out, map->wide * 8u);
            out = Put32(out, map->high * 8u);
            memcpy(out, p.made[k], bytes);
            out += bytes;
        }
        out = Put32(out, vertices);
        ok = MakeMesh(out, &in, vertices, different);
        out += mesh;
        memcpy(out, "TIL1", 4);
        out = Put32(out + 4, map->wide);
        out = Put32(out, map->high);
        for (size_t i = 0; i < tiles * 2u; i++) {
            *out++ = (uint8_t)map->words[i];
            *out++ = (uint8_t)(map->words[i] >> 8);
        }
        ok = ok && MakeRest(out, &in, map);
        if (!ok) {
            free(scene);
            scene = NULL;
        }
        *scene_size = total;
    }
    free(room);
    return scene;
}

uint8_t *Lufia2Hd2dModelScene(const uint8_t *model, size_t size,
                              size_t *scene_size) {
    if (size < 12u || memcmp(model, "L2M1", 4))
        return NULL;
    const uint32_t length = Get32(model + 4);
    if (length < 20u || length > MAX_CONTENTS || size > MAX_CONTENTS)
        return NULL;
    uint8_t *contents = (uint8_t *)malloc(length);
    uint8_t *scene = NULL;
    if (contents &&
        stbi_zlib_decode_noheader_buffer((char *)contents, (int)length,
                                         (const char *)model + 12,
                                         (int)(size - 12u)) == (int)length &&
        Crc32(0, contents, length) == Get32(model + 8) &&
        Get32(contents) >= 1u && Get32(contents) <= 3u) {
        const unsigned map_id = Get32(contents + 4);
        Map map;
        Input in = {contents + 20, contents + length};
        const uint8_t *pastes = NULL;
        uint32_t paste_count = 0;
        bool ok = true;
        if (Get32(contents) >= 2u) {
            const uint8_t *head = Take(&in, 4);
            paste_count = head ? Get32(head) : 0;
            pastes = head && paste_count <= 256u
                ? Take(&in, (size_t)paste_count * 12u) : NULL;
            ok = pastes != NULL;
        }
        if (ok && ReadMap(&map, map_id)) {
            if (map.wide == Get32(contents + 8) &&
                map.high == Get32(contents + 12) &&
                map.layout == Get32(contents + 16)) {
                for (uint32_t i = 0; ok && i < paste_count; i++)
                    ok = PasteTiles(&map, pastes + i * 12u);
                if (Get32(contents) == 3u)
                    memset(map.words + (size_t)map.wide * map.high, 0,
                           (size_t)map.wide * map.high * sizeof *map.words);
                if (ok)
                    scene = MakeScene(&map, map_id, in, scene_size);
            } else
                fprintf(stderr, "[hd2d] map %02X: this ROM has another map "
                                "than the 3D model\n", map_id);
            FreeMap(&map);
        }
    }
    free(contents);
    return scene;
}
