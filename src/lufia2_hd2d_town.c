#include "lufia2_hd2d_town.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <math.h>

/* The file, as build_town.py writes it, all little-endian:
 *
 *   "L2T3", u32 version (1), map id, tiles wide, tiles high, textures;
 *   per texture: u32 width, height, then width * height RGBA bytes;
 *   u32 vertex count, then that many vertices of ten floats;
 *   then chunks, each a tag and a u32 count: TIL1 (the tiles built from),
 *   STD1 (raised floor), CST1 (vertices that only throw shadow), DOR1
 *   (a room's doors, where daylight falls in), BND1 (the land built past
 *   the map's edges), CUT1 (what stays see-through when a tile is drawn
 *   anew). */

enum {
    /* Scene frames between two looks at whether the file has changed. */
    CHECK_EVERY = 120,
};

static struct {
    int map_id;                  /* -1 before the first question */
    bool present;
    long long stamp, size;
    unsigned since_check;
    Lufia2Hd2dTown town;
    uint8_t *texels;
    float *v;
    uint16_t *tile_words;        /* lower, then upper; NULL without them */
    uint8_t *tile_drawn;
    int16_t *stands;             /* five numbers a box; NULL without them */
    unsigned stand_count;
    float *casters;              /* vertices of ten floats; NULL without them */
    unsigned cast_count;
    float *doors;                /* four floats a door; NULL without them */
    unsigned door_count;
    int16_t *fires;              /* four numbers a fire; NULL without them */
    unsigned fire_count;
    uint32_t band[4];            /* cells past west, east, north, south */
    uint8_t *cuts;               /* 16 bytes a tile; NULL without them */
    unsigned cut_count;
    uint16_t *uprights;          /* four numbers a thing; NULL without them */
    unsigned upright_count;
    uint32_t generation;
} s_kept = {.map_id = -1};

static bool Stamp(const char *path, long long *stamp, long long *size) {
    struct stat info;
    if (stat(path, &info) != 0)
        return false;
    *stamp = (long long)info.st_mtime;
    *size = (long long)info.st_size;
    return true;
}

static void Forget(void) {
    free(s_kept.texels);
    free(s_kept.v);
    free(s_kept.tile_words);
    free(s_kept.tile_drawn);
    free(s_kept.stands);
    free(s_kept.casters);
    s_kept.casters = NULL;
    s_kept.cast_count = 0;
    free(s_kept.doors);
    s_kept.doors = NULL;
    s_kept.door_count = 0;
    free(s_kept.fires);
    s_kept.fires = NULL;
    s_kept.fire_count = 0;
    memset(s_kept.band, 0, sizeof s_kept.band);
    free(s_kept.cuts);
    s_kept.cuts = NULL;
    s_kept.cut_count = 0;
    free(s_kept.uprights);
    s_kept.uprights = NULL;
    s_kept.upright_count = 0;
    s_kept.texels = NULL;
    s_kept.v = NULL;
    s_kept.tile_words = NULL;
    s_kept.tile_drawn = NULL;
    s_kept.stands = NULL;
    s_kept.stand_count = 0;
    memset(&s_kept.town, 0, sizeof s_kept.town);
}

static bool Read32(FILE *f, uint32_t *out, unsigned count) {
    return fread(out, sizeof *out, count, f) == count;
}

static bool Load(const char *path, unsigned map_id) {
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    char magic[4];
    uint32_t head[5];
    bool ok = fread(magic, 1, 4, f) == 4 && !memcmp(magic, "L2T3", 4) &&
              Read32(f, head, 5) && head[0] == 1 && head[1] == map_id &&
              head[4] > 0 && head[4] <= 16;
    Lufia2Hd2dTown *town = &s_kept.town;
    if (ok) {
        town->map_id = head[1];
        town->tiles_wide = head[2];
        town->tiles_high = head[3];
        town->textures = head[4];
    }
    for (unsigned i = 0; ok && i < town->textures; i++) {
        uint32_t wh[2];
        ok = Read32(f, wh, 2) && wh[0] && wh[1] && wh[0] <= 4096 &&
             wh[1] <= 4096;
        if (!ok)
            break;
        if (!s_kept.texels) {
            town->tex_w = wh[0];
            town->tex_h = wh[1];
            s_kept.texels =
                (uint8_t *)malloc((size_t)wh[0] * wh[1] * 4u * town->textures);
            ok = s_kept.texels != NULL;
        }
        ok = ok && wh[0] == town->tex_w && wh[1] == town->tex_h;
        const size_t bytes = (size_t)wh[0] * wh[1] * 4u;
        ok = ok && fread(s_kept.texels + bytes * i, 1, bytes, f) == bytes;
    }
    uint32_t count = 0;
    ok = ok && Read32(f, &count, 1) && count && count % 3u == 0 &&
         count <= 8u * 1024u * 1024u;
    float *raw = NULL;
    if (ok) {
        raw = (float *)malloc((size_t)count * LUFIA2_HD2D_TOWN_FLOATS *
                              sizeof(float));
        s_kept.v = (float *)malloc((size_t)count * LUFIA2_HD2D_TOWN_FLOATS *
                                   sizeof(float));
        ok = raw && s_kept.v &&
             fread(raw, sizeof(float) * LUFIA2_HD2D_TOWN_FLOATS, count, f) ==
                 count;
    }
    /* What it is built from, tile by tile, if the builder wrote it: the
     * game draws a tile anew where the map no longer shows it (a door that
     * opened). A scene without it stays as built. */
    if (ok) {
        char tag[4];
        uint32_t dims[2];
        const size_t tiles = (size_t)town->tiles_wide * town->tiles_high;
        if (fread(tag, 1, 4, f) == 4 && !memcmp(tag, "TIL1", 4) &&
            Read32(f, dims, 2) && dims[0] == town->tiles_wide &&
            dims[1] == town->tiles_high && tiles &&
            (size_t)town->tex_w >= (size_t)town->tiles_wide * 8u &&
            (size_t)town->tex_h >= (size_t)town->tiles_high * 8u) {
            s_kept.tile_words = (uint16_t *)malloc(tiles * 2u * sizeof(uint16_t));
            s_kept.tile_drawn = (uint8_t *)malloc(tiles);
            if (!s_kept.tile_words || !s_kept.tile_drawn ||
                fread(s_kept.tile_words, sizeof(uint16_t), tiles * 2u, f) !=
                    tiles * 2u ||
                fread(s_kept.tile_drawn, 1, tiles, f) != tiles) {
                free(s_kept.tile_words);
                free(s_kept.tile_drawn);
                s_kept.tile_words = NULL;
                s_kept.tile_drawn = NULL;
            }
        }
        /* After it, chunks the builder may write, each a tag and a count:
         * where a sprite stands raised (a podium), STD1, boxes of map
         * columns, picture rows and a height; what only throws shadow (the
         * cut-away front wall of a room, at its full height), CST1,
         * vertices; a room's doors, DOR1, four floats each; what burns,
         * FIR1, a picture box each. Older games stop at the first chunk they
         * do not know. */
        while (s_kept.tile_words && fread(tag, 1, 4, f) == 4) {
            uint32_t n = 0;
            if (!Read32(f, &n, 1) || !n)
                break;
            if (!memcmp(tag, "STD1", 4) && n <= 4096u && !s_kept.stands) {
                s_kept.stands = (int16_t *)malloc((size_t)n * 5u *
                                                  sizeof(int16_t));
                if (s_kept.stands &&
                    fread(s_kept.stands, sizeof(int16_t), (size_t)n * 5u, f) ==
                        (size_t)n * 5u) {
                    s_kept.stand_count = n;
                    continue;
                }
                free(s_kept.stands);
                s_kept.stands = NULL;
                break;
            }
            if (!memcmp(tag, "CST1", 4) && n % 3u == 0 &&
                n <= 1024u * 1024u && !s_kept.casters) {
                s_kept.casters = (float *)malloc((size_t)n *
                    LUFIA2_HD2D_TOWN_FLOATS * sizeof(float));
                if (s_kept.casters &&
                    fread(s_kept.casters, sizeof(float) * LUFIA2_HD2D_TOWN_FLOATS,
                          n, f) == n) {
                    s_kept.cast_count = n;
                    continue;
                }
                free(s_kept.casters);
                s_kept.casters = NULL;
                break;
            }
            if (!memcmp(tag, "DOR1", 4) && n <= 64u && !s_kept.doors) {
                s_kept.doors = (float *)malloc((size_t)n * 4u * sizeof(float));
                if (s_kept.doors &&
                    fread(s_kept.doors, sizeof(float) * 4u, n, f) == n) {
                    s_kept.door_count = n;
                    continue;
                }
                free(s_kept.doors);
                s_kept.doors = NULL;
                break;
            }
            if (!memcmp(tag, "FIR1", 4) && n <= 255u && !s_kept.fires) {
                s_kept.fires = (int16_t *)malloc((size_t)n * 4u *
                                                 sizeof(int16_t));
                if (s_kept.fires &&
                    fread(s_kept.fires, sizeof(int16_t), (size_t)n * 4u, f) ==
                        (size_t)n * 4u) {
                    s_kept.fire_count = n;
                    continue;
                }
                free(s_kept.fires);
                s_kept.fires = NULL;
                break;
            }
            /* The land past the map's edges (BND1): cells west, east,
             * north and south, as the widescreen room data extends it. */
            if (!memcmp(tag, "BND1", 4) && n == 4u) {
                uint32_t cells[4];
                if (Read32(f, cells, 4) && cells[0] <= 64u &&
                    cells[1] <= 64u && cells[2] <= 64u && cells[3] <= 64u) {
                    memcpy(s_kept.band, cells, sizeof cells);
                    continue;
                }
                memset(s_kept.band, 0, sizeof s_kept.band);
                break;
            }
            /* What stays see-through when a tile is drawn anew (CUT1):
             * per tile its column, row, lower and upper word and eight
             * bytes of a bit per texel. */
            if (!memcmp(tag, "CUT1", 4) && n <= 4096u && !s_kept.cuts) {
                s_kept.cuts = (uint8_t *)malloc((size_t)n * 16u);
                if (s_kept.cuts && fread(s_kept.cuts, 16u, n, f) == n) {
                    s_kept.cut_count = n;
                    continue;
                }
                free(s_kept.cuts);
                s_kept.cuts = NULL;
                break;
            }
            /* What is pushed about and drawn upright (UPR1). */
            if (!memcmp(tag, "UPR1", 4) && n <= 64u && !s_kept.uprights) {
                s_kept.uprights = (uint16_t *)malloc((size_t)n * 4u *
                                                     sizeof(uint16_t));
                bool fits = s_kept.uprights &&
                            fread(s_kept.uprights, sizeof(uint16_t) * 4u, n,
                                  f) == n;
                for (uint32_t i = 0; fits && i < n; i++) {
                    const uint16_t *u = s_kept.uprights + (size_t)i * 4u;
                    fits = u[2] && u[3] && u[2] <= 8u && u[3] <= 8u &&
                           u[0] + u[2] <= town->tiles_wide &&
                           u[1] + u[3] <= town->tiles_high;
                }
                if (fits) {
                    s_kept.upright_count = n;
                    continue;
                }
                free(s_kept.uprights);
                s_kept.uprights = NULL;
                break;
            }
            break;
        }
    }
    fclose(f);
    if (!ok) {
        free(raw);
        Forget();
        return false;
    }

    /* The water surface goes last: it is drawn after the rest, see-through,
     * and casts no shadow. */
    const size_t stride = LUFIA2_HD2D_TOWN_FLOATS;
    unsigned n = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (unsigned t = 0; t < count; t += 3) {
            const float kind = raw[(size_t)t * stride + 9];
            const bool surface =
                (int)(kind + 0.5f) == LUFIA2_HD2D_TOWN_SURFACE;
            if (surface != (pass == 1))
                continue;
            memcpy(s_kept.v + (size_t)n * stride, raw + (size_t)t * stride,
                   3 * stride * sizeof(float));
            n += 3;
        }
        if (pass == 0)
            town->surface_from = n;
    }
    free(raw);
    town->vertices = count;
    town->has_walk = false;
    for (unsigned t = 0; t < count; t += 3)
        if ((int)(s_kept.v[(size_t)t * stride + 9] + 0.5f) &
            LUFIA2_HD2D_TOWN_WALK) {
            town->has_walk = true;
            break;
        }
    for (int k = 0; k < 3; k++) {
        town->lo[k] = 1e9f;
        town->hi[k] = -1e9f;
    }
    for (unsigned i = 0; i < count; i++)
        for (int k = 0; k < 3; k++) {
            const float value = s_kept.v[(size_t)i * stride + (size_t)k];
            if (value < town->lo[k]) town->lo[k] = value;
            if (value > town->hi[k]) town->hi[k] = value;
        }
    town->texels = s_kept.texels;
    town->v = s_kept.v;
    if (s_kept.tile_words) {
        const size_t tiles = (size_t)town->tiles_wide * town->tiles_high;
        town->tile_lower = s_kept.tile_words;
        town->tile_upper = s_kept.tile_words + tiles;
        town->tile_drawn = s_kept.tile_drawn;
    }
    town->stands = s_kept.stands;
    town->stand_count = s_kept.stand_count;
    town->casters = s_kept.casters;
    town->cast_count = s_kept.cast_count;
    town->doors = s_kept.doors;
    town->door_count = s_kept.door_count;
    town->fires = s_kept.fires;
    town->fire_count = s_kept.fire_count;
    for (int k = 0; k < 4; k++)
        town->band[k] = s_kept.band[k];
    town->cuts = s_kept.cuts;
    town->cut_count = s_kept.cut_count;
    town->uprights = s_kept.uprights;
    town->upright_count = s_kept.upright_count;
    town->generation = ++s_kept.generation;
    return true;
}

const Lufia2Hd2dTown *Lufia2Hd2dTownFor(unsigned map_id) {
    const bool same = s_kept.map_id == (int)map_id;
    if (same && ++s_kept.since_check < CHECK_EVERY)
        return s_kept.present ? &s_kept.town : NULL;
    s_kept.since_check = 0;

    const char *directory = getenv("LUFIA2_HD2D_TOWN3D");
    if (!directory || !*directory) {
        if (s_kept.present)
            Forget();
        s_kept.present = false;
        s_kept.map_id = (int)map_id;
        return NULL;
    }
    char path[1200];
    snprintf(path, sizeof path, "%s/map_%02X.l2t3", directory, map_id);
    long long stamp = 0, size = 0;
    const bool there = Stamp(path, &stamp, &size);
    if (same && there == s_kept.present &&
        (!there || (stamp == s_kept.stamp && size == s_kept.size)))
        return s_kept.present ? &s_kept.town : NULL;

    Forget();
    s_kept.map_id = (int)map_id;
    s_kept.stamp = stamp;
    s_kept.size = size;
    s_kept.present = there && Load(path, map_id);
    if (s_kept.present)
        fprintf(stderr, "[hd2d] map %02X: 3D town, %u triangles, from %s\n",
                map_id, s_kept.town.vertices / 3u, path);
    else if (there)
        fprintf(stderr, "[hd2d] map %02X: cannot read %s\n", map_id, path);
    return s_kept.present ? &s_kept.town : NULL;
}

/* ---- the lights of a room ------------------------------------------- */

/* The scene's fifth picture is the map as the game draws it (build_town.py
 * writes the ground, what stands in the lower, the upper and both layers,
 * then the whole picture). A window is a run of pane pixels in it that the
 * scene shows on an upright face looking south, the way the back walls
 * stand (TEMPORARY, until the builder lists windows too). A fire is a box
 * of the picture the scene lists (FIR1: a hearth, a brazier, a candle, a
 * torch on a wall, whatever the map draws burning), and only where its
 * picture shows flame; each is a fire of its own. */
enum {
    LIGHT_FULL_PICTURE = 4,
    LIGHT_MIN_PANE = 12,
    LIGHT_MIN_FLAME = 6,
};

enum { CLASS_NONE = 0, CLASS_PANE, CLASS_FLAME };

static unsigned ColourClass(const uint8_t *rgba) {
    const int r = rgba[0], g = rgba[1], b = rgba[2];
    if (rgba[3] < 128)
        return CLASS_NONE;
    /* Pale blue glass, and its shade. */
    if (b >= 170 && b > r + 25 && g > r + 10)
        return CLASS_PANE;
    /* Embers and flame: red to orange, nothing of blue. */
    if (r >= 90 && r > 2 * g && r > 3 * b)
        return CLASS_FLAME;
    return CLASS_NONE;
}

static bool CellHidden(const uint8_t *hidden, unsigned cells_wide,
                       unsigned cells_high, int u, int v) {
    if (!hidden)
        return false;
    const int cx = u >> 4, cy = v >> 4;
    if (cx < 0 || cy < 0 || cx >= (int)cells_wide || cy >= (int)cells_high)
        return true;
    return hidden[(size_t)cy * cells_wide + (size_t)cx] != 0;
}

unsigned Lufia2Hd2dTownLights(const Lufia2Hd2dTown *town,
                              const uint8_t *hidden, unsigned cells_wide,
                              unsigned cells_high, Lufia2Hd2dTownLight *out,
                              unsigned max) {
    if (!town || !out || !max || town->textures <= LIGHT_FULL_PICTURE)
        return 0;
    const int wide = (int)town->tex_w, high = (int)town->tex_h;
    const size_t texels = (size_t)wide * (size_t)high;
    const uint8_t *full =
        town->texels + texels * 4u * LIGHT_FULL_PICTURE;

    /* The pixels worth a look: panes anywhere in the rooms shown, flame in
     * a drawn fireplace. Each gets the place of the front-most face that
     * shows it. */
    uint8_t *want = (uint8_t *)calloc(texels, 1);
    uint8_t *fire_of = (uint8_t *)calloc(texels, 1);  /* fire + 1 */
    int32_t *slot = (int32_t *)malloc(texels * sizeof(int32_t));
    if (!want || !fire_of || !slot) {
        free(want);
        free(fire_of);
        free(slot);
        return 0;
    }
    unsigned wanted = 0;
    for (int v = 0; v < high; v++)
        for (int u = 0; u < wide; u++) {
            const size_t at = (size_t)v * (size_t)wide + (size_t)u;
            slot[at] = -1;
            if (CellHidden(hidden, cells_wide, cells_high, u, v))
                continue;
            if (ColourClass(full + at * 4u) == CLASS_PANE) {
                want[at] = CLASS_PANE;
                slot[at] = (int32_t)wanted++;
            }
        }
    for (unsigned f = 0; f < town->fire_count && f < 255u; f++) {
        const int16_t *fire = town->fires + (size_t)f * 4u;
        for (int v = fire[1]; v < fire[3] && v < high; v++)
            for (int u = fire[0]; u < fire[2] && u < wide; u++) {
                const size_t at = (size_t)v * (size_t)wide + (size_t)u;
                if (u < 0 || v < 0 || want[at] ||
                    CellHidden(hidden, cells_wide, cells_high, u, v) ||
                    ColourClass(full + at * 4u) != CLASS_FLAME)
                    continue;
                want[at] = CLASS_FLAME;
                fire_of[at] = (uint8_t)(f + 1u);
                slot[at] = (int32_t)wanted++;
            }
    }
    float *front = wanted ? (float *)malloc((size_t)wanted * 4u *
                                            sizeof(float))
                          : NULL;
    if (!front) {
        free(want);
        free(fire_of);
        free(slot);
        return 0;
    }
    for (unsigned i = 0; i < wanted; i++)
        front[i * 4u] = -1e9f;

    /* Every upright face that looks along z, pixel by pixel of its picture:
     * where it shows the pixel itself, opaque and of the same kind, the
     * point nearest the game's eye (largest y + z) keeps it. */
    const size_t stride = LUFIA2_HD2D_TOWN_FLOATS;
    for (unsigned t = 0; t + 2u < town->surface_from; t += 3) {
        const float *p0 = town->v + (size_t)t * stride;
        const float *p1 = p0 + stride, *p2 = p1 + stride;
        const int kind = (int)(p0[9] + 0.5f) % LUFIA2_HD2D_TOWN_WALK;  /* no flags */
        if (kind != LUFIA2_HD2D_TOWN_DRAWN && kind != LUFIA2_HD2D_TOWN_MADE)
            continue;
        const float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        const float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1],
                            e1[2] * e2[0] - e1[0] * e2[2],
                            e1[0] * e2[1] - e1[1] * e2[0]};
        const float length = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (length < 1e-6f || fabsf(n[2]) < 0.9f * length)
            continue;
        const unsigned layer = (unsigned)(p0[5] + 0.5f);
        if (layer >= town->textures)
            continue;
        const uint8_t *own = town->texels + texels * 4u * layer;
        const float u0 = p0[3], v0 = p0[4], u1 = p1[3], v1 = p1[4];
        const float u2 = p2[3], v2 = p2[4];
        const float den = (v1 - v2) * (u0 - u2) + (u2 - u1) * (v0 - v2);
        if (fabsf(den) < 1e-6f)
            continue;
        const int ua = (int)floorf(fminf(u0, fminf(u1, u2)));
        const int ub = (int)ceilf(fmaxf(u0, fmaxf(u1, u2)));
        const int va = (int)floorf(fminf(v0, fminf(v1, v2)));
        const int vb = (int)ceilf(fmaxf(v0, fmaxf(v1, v2)));
        for (int v = va < 0 ? 0 : va; v < vb && v < high; v++)
            for (int u = ua < 0 ? 0 : ua; u < ub && u < wide; u++) {
                const size_t at = (size_t)v * (size_t)wide + (size_t)u;
                if (slot[at] < 0 || ColourClass(own + at * 4u) != want[at])
                    continue;
                const float pu = (float)u + 0.5f, pv = (float)v + 0.5f;
                const float l0 =
                    ((v1 - v2) * (pu - u2) + (u2 - u1) * (pv - v2)) / den;
                const float l1 =
                    ((v2 - v0) * (pu - u2) + (u0 - u2) * (pv - v2)) / den;
                const float l2 = 1.0f - l0 - l1;
                if (l0 < -1e-4f || l1 < -1e-4f || l2 < -1e-4f)
                    continue;
                float point[3];
                for (int k = 0; k < 3; k++)
                    point[k] = l0 * p0[k] + l1 * p1[k] + l2 * p2[k];
                /* Only where the face shows the pixel on its own ray, the
                 * game's column x and row z - y: a made-up face that
                 * borrows a column of the picture does not count. */
                if (fabsf(point[0] - pu) > 1.0f ||
                    fabsf(point[2] - point[1] - pv) > 1.0f)
                    continue;
                float *keep = front + (size_t)slot[at] * 4u;
                if (point[1] + point[2] <= keep[0])
                    continue;
                keep[0] = point[1] + point[2];
                keep[1] = point[0];
                keep[2] = point[1];
                keep[3] = point[2];
            }
    }

    /* Panes: each run of them, side by side in the picture, is a window.
     * Flames: all of a fireplace's are one fire. */
    Lufia2Hd2dTownLight found[64];
    unsigned count = 0;
    int32_t *queue = (int32_t *)malloc((size_t)wanted * sizeof(int32_t) +
                                       sizeof(int32_t));
    for (int v = 0; queue && v < high; v++)
        for (int u = 0; u < wide; u++) {
            const size_t start = (size_t)v * (size_t)wide + (size_t)u;
            if (slot[start] < 0 || front[(size_t)slot[start] * 4u] < -1e8f)
                continue;
            const unsigned kind = want[start];
            Lufia2Hd2dTownLight light = {
                kind == CLASS_FLAME ? LUFIA2_HD2D_LIGHT_FLAME
                                    : LUFIA2_HD2D_LIGHT_WINDOW,
                {1e9f, 1e9f, 1e9f}, {-1e9f, -1e9f, -1e9f},
                {1e9f, 1e9f, -1e9f, -1e9f}, 0};
            unsigned head = 0, tail = 0;
            queue[tail++] = (int32_t)start;
            slot[start] = -1 - slot[start];          /* taken */
            while (head < tail) {
                const size_t at = (size_t)queue[head++];
                const int au = (int)(at % (size_t)wide);
                const int av = (int)(at / (size_t)wide);
                const float *keep = front + (size_t)(-1 - slot[at]) * 4u;
                for (int k = 0; k < 3; k++) {
                    light.lo[k] = fminf(light.lo[k], keep[1 + k]);
                    light.hi[k] = fmaxf(light.hi[k], keep[1 + k]);
                }
                light.uv[0] = fminf(light.uv[0], (float)au);
                light.uv[1] = fminf(light.uv[1], (float)av);
                light.uv[2] = fmaxf(light.uv[2], (float)au + 1.0f);
                light.uv[3] = fmaxf(light.uv[3], (float)av + 1.0f);
                light.pixels++;
                const int next[4][2] = {{au + 1, av}, {au - 1, av},
                                        {au, av + 1}, {au, av - 1}};
                for (int i = 0; i < 4; i++) {
                    const int nu = next[i][0], nv = next[i][1];
                    if (nu < 0 || nv < 0 || nu >= wide || nv >= high)
                        continue;
                    const size_t to = (size_t)nv * (size_t)wide + (size_t)nu;
                    /* A fire's flames lie apart between the bars. */
                    const bool near =
                        kind == CLASS_FLAME ||
                        (abs(nu - au) + abs(nv - av)) == 1;
                    if (!near || slot[to] < 0 || want[to] != kind ||
                        front[(size_t)slot[to] * 4u] < -1e8f)
                        continue;
                    slot[to] = -1 - slot[to];
                    queue[tail++] = (int32_t)to;
                }
                /* Flames: join every other flame pixel of the fireplace,
                 * and of that one only (two braziers are two fires). */
                if (kind == CLASS_FLAME && head == tail) {
                    for (size_t o = 0; o < texels; o++)
                        if (slot[o] >= 0 && want[o] == CLASS_FLAME &&
                            fire_of[o] == fire_of[start] &&
                            front[(size_t)slot[o] * 4u] > -1e8f) {
                            slot[o] = -1 - slot[o];
                            queue[tail++] = (int32_t)o;
                        }
                }
            }
            const unsigned least =
                kind == CLASS_FLAME ? LIGHT_MIN_FLAME : LIGHT_MIN_PANE;
            if (light.pixels >= least &&
                count < sizeof found / sizeof found[0])
                found[count++] = light;
        }
    free(queue);
    free(front);
    free(want);
    free(fire_of);
    free(slot);

    /* Fires first, then the windows, largest first. */
    for (unsigned i = 1; i < count; i++)
        for (unsigned j = i; j > 0; j--) {
            const Lufia2Hd2dTownLight *a = &found[j - 1], *b = &found[j];
            const bool swap =
                a->kind != b->kind ? b->kind == LUFIA2_HD2D_LIGHT_FLAME
                                   : b->pixels > a->pixels;
            if (!swap)
                break;
            const Lufia2Hd2dTownLight keep = found[j - 1];
            found[j - 1] = found[j];
            found[j] = keep;
        }
    if (count > max)
        count = max;
    memcpy(out, found, (size_t)count * sizeof *out);
    return count;
}
