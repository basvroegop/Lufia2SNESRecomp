#include "lufia2_hd2d_town.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <math.h>

#include <SDL3/SDL.h>

#include "lufia2_hd2d_model.h"
#include "lufia2_hd2d_objects.h"

/* A scene, as build_town.py writes it or a model gives it, all little-endian:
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

/* A scene file is tens of megabytes: read and made ready on a thread of its
 * own, ahead of the map it is for (Lufia2Hd2dTownAhead), and the last few
 * are kept, for the way back out of a house. */
enum {
    SCENES = 4,                  /* shown, coming, and two gone by */
    /* Files read through once, so that the system has them at hand, in the
     * thread's spare time: those of the maps numbered next to the one shown,
     * where its houses and the places round it are. */
    WARM_REACH = 4,
    WARM_BLOCK = 1024 * 1024,
};
static const long long kWarmLimit = 1024ll * 1024 * 1024;

typedef enum SceneState {
    SCENE_FREE = 0,
    SCENE_ASKED,                 /* waits for the thread */
    SCENE_LOADING,               /* the thread's alone */
    SCENE_READY,
    SCENE_BAD,                   /* there, but not to be read */
} SceneState;

/* A pixel of the scene's full picture that gives light: a pane or a flame,
 * and the point of the front-most face that shows it. */
typedef struct LightPixel {
    int32_t at;                  /* in the picture, row by row */
    uint8_t kind, fire;          /* its class; of a flame, the fire + 1 */
    float point[3];
} LightPixel;

struct Lufia2Hd2dTownSeen {
    unsigned count;
    LightPixel *pixel;           /* in the picture's order */
    int32_t *index;              /* per texel, its pixel, or -1 */
};

typedef struct Scene {
    SceneState state;
    int map_id;
    long long stamp, size;       /* of the file it was asked from */
    uint32_t used;               /* when last asked for */
    char path[1200];
    Lufia2Hd2dTown town;
    uint8_t *texels, *ready_texels;
    float *v;
    uint16_t *tile_words;        /* lower, then upper; NULL without them */
    uint8_t *tile_drawn;
    float *tile_box;             /* six floats a tile; NULL without words */
    int16_t *stands;             /* five numbers a box; NULL without them */
    unsigned stand_count;
    int16_t *bridges;
    unsigned bridge_count;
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
    uint16_t *floods;            /* ten numbers a box; NULL without them */
    unsigned flood_count;
    struct Lufia2Hd2dTownSeen seen;
} Scene;

/* The main thread's: which map is shown, by which scene (NULL without one),
 * what is asked for ahead of its map, and what is to take the shown one's
 * place once its file has changed. */
static struct {
    int map_id;                  /* -1 before the first question */
    Scene *shown, *coming, *again;
    int coming_id;               /* the map last asked ahead; -1 none */
    long long coming_stamp;
    unsigned since_check;
    uint32_t generation, clock;
} s_kept = {.map_id = -1, .coming_id = -1};

/* Shared with the thread, under the lock: the scenes' states, the files to
 * read through. What a scene holds is the thread's while it is loading and
 * the main thread's otherwise. */
static struct {
    SDL_Mutex *lock;
    SDL_Condition *asked, *done;
    SDL_Thread *thread;
    bool failed, quit;
    uint32_t contents;
    int warm[2 * WARM_REACH];    /* the maps whose files to read through */
    unsigned warm_count;
    bool warmed[256];
} s_loader;

static Scene s_scene[SCENES];

static bool Stamp(const char *path, long long *stamp, long long *size) {
    struct stat info;
    if (stat(path, &info) != 0)
        return false;
    *stamp = (long long)info.st_mtime;
    *size = (long long)info.st_size;
    return true;
}

/* Lets go of what a scene holds; its state is the caller's affair. */
static void Forget(Scene *scene) {
    free(scene->texels);
    free(scene->ready_texels);
    free(scene->v);
    free(scene->tile_words);
    free(scene->tile_drawn);
    free(scene->tile_box);
    free(scene->stands);
    free(scene->bridges);
    free(scene->casters);
    free(scene->doors);
    free(scene->fires);
    free(scene->cuts);
    free(scene->uprights);
    free(scene->floods);
    free(scene->seen.pixel);
    free(scene->seen.index);
    scene->texels = scene->ready_texels = NULL;
    scene->v = NULL;
    scene->tile_words = NULL;
    scene->tile_drawn = NULL;
    scene->tile_box = NULL;
    scene->stands = NULL;
    scene->casters = NULL;
    scene->doors = NULL;
    scene->fires = NULL;
    scene->cuts = NULL;
    scene->uprights = NULL;
    scene->upright_count = 0;
    scene->floods = NULL;
    scene->flood_count = 0;
    scene->bridge_count = scene->stand_count = scene->cast_count = scene->door_count = 0;
    scene->fire_count = scene->cut_count = 0;
    memset(scene->band, 0, sizeof scene->band);
    memset(&scene->seen, 0, sizeof scene->seen);
    memset(&scene->town, 0, sizeof scene->town);
}

/* A scene's bytes, taken from the front. */
typedef struct Bytes {
    const uint8_t *at;
    size_t left;
} Bytes;

/* As fread: `count` items of `size` bytes, or none of them. */
static size_t Take(void *out, size_t size, size_t count, Bytes *from) {
    if (count > from->left / size)
        return 0;
    memcpy(out, from->at, size * count);
    from->at += size * count;
    from->left -= size * count;
    return count;
}

static bool Take32(Bytes *from, uint32_t *out, unsigned count) {
    return Take(out, sizeof *out, count, from) == count;
}

/* The scene in a file, which may hold a model instead (lufia2_hd2d_model.h);
 * for the caller to free, NULL when it is not to be had. */
static uint8_t *SceneBytes(const char *path, size_t *size) {
    size_t held = 0;
    uint8_t *file = (uint8_t *)SDL_LoadFile(path, &held);
    uint8_t *bytes = NULL;
    if (file && held >= 4 && !memcmp(file, "L2M1", 4)) {
        bytes = Lufia2Hd2dModelScene(file, held, size);
    } else if (file && (bytes = (uint8_t *)malloc(held ? held : 1)) != NULL) {
        memcpy(bytes, file, held);
        *size = held;
    }
    SDL_free(file);
    return bytes;
}

static bool FindSeen(Scene *scene);
static void MeasureTiles(Scene *scene);

/* Reads a scene and makes ready what the game needs of it; on the loader's
 * thread, with nothing but the scene to touch. */
static bool Load(Scene *scene) {
    const char *path = scene->path;
    const unsigned map_id = (unsigned)scene->map_id;
    Bytes left = {0}, *f = &left;
    uint8_t *bytes = SceneBytes(path, &left.left);
    if (!bytes)
        return false;
    left.at = bytes;
    char magic[4];
    uint32_t head[5];
    bool ok = Take(magic, 1, 4, f) == 4 && !memcmp(magic, "L2T3", 4) &&
              Take32(f, head, 5) && head[0] == 1 && head[1] == map_id &&
              head[4] > 0 && head[4] <= 16;
    Lufia2Hd2dTown *town = &scene->town;
    if (ok) {
        town->map_id = head[1];
        town->tiles_wide = head[2];
        town->tiles_high = head[3];
        town->textures = head[4];
    }
    for (unsigned i = 0; ok && i < town->textures; i++) {
        uint32_t wh[2];
        ok = Take32(f, wh, 2) && wh[0] && wh[1] && wh[0] <= 4096 &&
             wh[1] <= 4096;
        if (!ok)
            break;
        if (!scene->texels) {
            town->tex_w = wh[0];
            town->tex_h = wh[1];
            scene->texels =
                (uint8_t *)malloc((size_t)wh[0] * wh[1] * 4u * town->textures);
            ok = scene->texels != NULL;
        }
        ok = ok && wh[0] == town->tex_w && wh[1] == town->tex_h;
        const size_t picture = (size_t)wh[0] * wh[1] * 4u;
        ok = ok && Take(scene->texels + picture * i, 1, picture,
                        f) == picture;
    }
    uint32_t count = 0;
    ok = ok && Take32(f, &count, 1) && count && count % 3u == 0 &&
         count <= 8u * 1024u * 1024u;
    float *raw = NULL;
    if (ok) {
        raw = (float *)malloc((size_t)count * LUFIA2_HD2D_TOWN_FLOATS *
                              sizeof(float));
        scene->v = (float *)malloc((size_t)count * LUFIA2_HD2D_TOWN_FLOATS *
                                   sizeof(float));
        ok = raw && scene->v &&
             Take(raw, sizeof(float) * LUFIA2_HD2D_TOWN_FLOATS, count, f) ==
                 count;
    }
    /* What it is built from, tile by tile, if the builder wrote it: the
     * game draws a tile anew where the map no longer shows it (a door that
     * opened). A scene without it stays as built. */
    if (ok) {
        char tag[4];
        uint32_t dims[2];
        const size_t tiles = (size_t)town->tiles_wide * town->tiles_high;
        if (Take(tag, 1, 4, f) == 4 && !memcmp(tag, "TIL1", 4) &&
            Take32(f, dims, 2) && dims[0] == town->tiles_wide &&
            dims[1] == town->tiles_high && tiles &&
            (size_t)town->tex_w >= (size_t)town->tiles_wide * 8u &&
            (size_t)town->tex_h >= (size_t)town->tiles_high * 8u) {
            scene->tile_words = (uint16_t *)malloc(tiles * 2u * sizeof(uint16_t));
            scene->tile_drawn = (uint8_t *)malloc(tiles);
            if (!scene->tile_words || !scene->tile_drawn ||
                Take(scene->tile_words, sizeof(uint16_t), tiles * 2u, f) !=
                    tiles * 2u ||
                Take(scene->tile_drawn, 1, tiles, f) != tiles) {
                free(scene->tile_words);
                free(scene->tile_drawn);
                scene->tile_words = NULL;
                scene->tile_drawn = NULL;
            }
        }
        /* After it, chunks the builder may write, each a tag and a count:
         * where a sprite stands raised (a podium), STD1, boxes of map
         * columns, picture rows and a height; what only throws shadow (the
         * cut-away front wall of a room, at its full height), CST1,
         * vertices; a room's doors, DOR1, four floats each; what burns,
         * FIR1, a picture box each. Older games stop at the first chunk they
         * do not know. */
        while (scene->tile_words && Take(tag, 1, 4, f) == 4) {
            uint32_t n = 0;
            if (!Take32(f, &n, 1) || !n)
                break;
            if (!memcmp(tag, "STD1", 4) && n <= 4096u && !scene->stands) {
                scene->stands = (int16_t *)malloc((size_t)n * 5u *
                                                  sizeof(int16_t));
                if (scene->stands &&
                    Take(scene->stands, sizeof(int16_t), (size_t)n * 5u, f) ==
                        (size_t)n * 5u) {
                    scene->stand_count = n;
                    continue;
                }
                free(scene->stands);
                scene->stands = NULL;
                break;
            }
            if (!memcmp(tag, "CST1", 4) && n % 3u == 0 &&
                n <= 1024u * 1024u && !scene->casters) {
                scene->casters = (float *)malloc((size_t)n *
                    LUFIA2_HD2D_TOWN_FLOATS * sizeof(float));
                if (scene->casters &&
                    Take(scene->casters, sizeof(float) * LUFIA2_HD2D_TOWN_FLOATS,
                          n, f) == n) {
                    scene->cast_count = n;
                    continue;
                }
                free(scene->casters);
                scene->casters = NULL;
                break;
            }
            if (!memcmp(tag, "DOR1", 4) && n <= 64u && !scene->doors) {
                scene->doors = (float *)malloc((size_t)n * 4u * sizeof(float));
                if (scene->doors &&
                    Take(scene->doors, sizeof(float) * 4u, n, f) == n) {
                    scene->door_count = n;
                    continue;
                }
                free(scene->doors);
                scene->doors = NULL;
                break;
            }
            if (!memcmp(tag, "FIR1", 4) && n <= 255u && !scene->fires) {
                scene->fires = (int16_t *)malloc((size_t)n * 4u *
                                                 sizeof(int16_t));
                if (scene->fires &&
                    Take(scene->fires, sizeof(int16_t), (size_t)n * 4u, f) ==
                        (size_t)n * 4u) {
                    scene->fire_count = n;
                    continue;
                }
                free(scene->fires);
                scene->fires = NULL;
                break;
            }
            /* The land past the map's edges (BND1): cells west, east,
             * north and south, as the widescreen room data extends it. */
            if (!memcmp(tag, "BND1", 4) && n == 4u) {
                uint32_t cells[4];
                if (Take32(f, cells, 4) && cells[0] <= 64u &&
                    cells[1] <= 64u && cells[2] <= 64u && cells[3] <= 64u) {
                    memcpy(scene->band, cells, sizeof cells);
                    continue;
                }
                memset(scene->band, 0, sizeof scene->band);
                break;
            }
            /* What stays see-through when a tile is drawn anew (CUT1):
             * per tile its column, row, lower and upper word and eight
             * bytes of a bit per texel. */
            if (!memcmp(tag, "CUT1", 4) && n <= 4096u && !scene->cuts) {
                scene->cuts = (uint8_t *)malloc((size_t)n * 16u);
                if (scene->cuts && Take(scene->cuts, 16u, n, f) == n) {
                    scene->cut_count = n;
                    continue;
                }
                free(scene->cuts);
                scene->cuts = NULL;
                break;
            }
            /* What is pushed about and drawn upright (UPR1). */
            if (!memcmp(tag, "UPR1", 4) && n <= 64u && !scene->uprights) {
                scene->uprights = (uint16_t *)malloc((size_t)n * 4u *
                                                     sizeof(uint16_t));
                bool fits = scene->uprights &&
                            Take(scene->uprights, sizeof(uint16_t) * 4u, n,
                                  f) == n;
                for (uint32_t i = 0; fits && i < n; i++) {
                    const uint16_t *u = scene->uprights + (size_t)i * 4u;
                    fits = u[2] && u[3] && u[2] <= 8u && u[3] <= 8u &&
                           u[0] + u[2] <= town->tiles_wide &&
                           u[1] + u[3] <= town->tiles_high;
                }
                if (fits) {
                    scene->upright_count = n;
                    continue;
                }
                free(scene->uprights);
                scene->uprights = NULL;
                break;
            }
            /* Channels whose water rises and falls (FLD1). */
            if (!memcmp(tag, "FLD1", 4) && n <= LUFIA2_HD2D_TOWN_FLOODS &&
                !scene->floods) {
                const size_t size = LUFIA2_HD2D_TOWN_FLOOD * sizeof(uint16_t);
                scene->floods = (uint16_t *)malloc((size_t)n * size + 1u);
                bool fits = scene->floods &&
                            Take(scene->floods, size, n, f) == n;
                for (uint32_t i = 0; fits && i < n; i++) {
                    const uint16_t *b =
                        scene->floods + (size_t)i * LUFIA2_HD2D_TOWN_FLOOD;
                    for (int k = 0; k < 8; k += 4)
                        fits = fits && b[k] < b[k + 2] &&
                               b[k + 1] < b[k + 3] &&
                               b[k + 2] <= town->tiles_wide &&
                               b[k + 3] <= town->tiles_high;
                }
                if (fits) {
                    scene->flood_count = n;
                    continue;
                }
                free(scene->floods);
                scene->floods = NULL;
                break;
            }
            /* A tower's outside, built round (RND1). */
            if (!memcmp(tag, "RND1", 4) && n && n <= 16u) {
                if (Take(town->round, sizeof town->round[0], n, f) == n) {
                    town->round_count = n;
                    continue;
                }
                break;
            }
            /* Which of STD1's boxes are bridges (BRG1). */
            if (!memcmp(tag, "BRG1", 4) && n <= 256u && !scene->bridges) {
                const size_t size = 5u * sizeof(int16_t);
                scene->bridges = (int16_t *)malloc((size_t)n * size);
                if (scene->bridges &&
                    Take(scene->bridges, size, n, f) == n) {
                    scene->bridge_count = n;
                    continue;
                }
                free(scene->bridges);
                scene->bridges = NULL;
                break;
            }
            break;
        }
    }
    free(bytes);
    if (!ok) {
        free(raw);
        Forget(scene);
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
            memcpy(scene->v + (size_t)n * stride, raw + (size_t)t * stride,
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
        if ((int)(scene->v[(size_t)t * stride + 9] + 0.5f) &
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
            const float value = scene->v[(size_t)i * stride + (size_t)k];
            if (value < town->lo[k]) town->lo[k] = value;
            if (value > town->hi[k]) town->hi[k] = value;
        }
    town->texels = scene->texels;
    town->v = scene->v;
    if (scene->tile_words) {
        const size_t tiles = (size_t)town->tiles_wide * town->tiles_high;
        town->tile_lower = scene->tile_words;
        town->tile_upper = scene->tile_words + tiles;
        town->tile_drawn = scene->tile_drawn;
    }
    town->stands = scene->stands;
    town->stand_count = scene->stand_count;
    town->bridges = scene->bridges;
    town->bridge_count = scene->bridge_count;
    town->casters = scene->casters;
    town->cast_count = scene->cast_count;
    town->doors = scene->doors;
    town->door_count = scene->door_count;
    town->fires = scene->fires;
    town->fire_count = scene->fire_count;
    for (int k = 0; k < 4; k++)
        town->band[k] = scene->band[k];
    town->cuts = scene->cuts;
    town->cut_count = scene->cut_count;
    town->uprights = scene->uprights;
    town->upright_count = scene->upright_count;
    town->floods = scene->floods;
    town->flood_count = scene->flood_count;
    /* The pictures premultiplied, so that a filtered edge stays clean, as
     * the renderer uploads them. */
    {
        const size_t texels =
            (size_t)town->tex_w * town->tex_h * town->textures;
        scene->ready_texels = (uint8_t *)malloc(texels * 4u);
        if (scene->ready_texels)
            Lufia2Hd2dTownPremultiply(scene->ready_texels, scene->texels,
                                      texels);
        town->ready_texels = scene->ready_texels;
    }
    if (scene->tile_words)
        MeasureTiles(scene);
    town->tile_box = scene->tile_box;
    if (FindSeen(scene))
        town->seen = &scene->seen;
    return true;
}

void Lufia2Hd2dTownPremultiply(uint8_t *out, const uint8_t *in,
                               size_t texels) {
    for (size_t i = 0; i < texels; i++, in += 4, out += 4) {
        const unsigned a = in[3];
        out[0] = (uint8_t)((in[0] * a + 127u) / 255u);
        out[1] = (uint8_t)((in[1] * a + 127u) / 255u);
        out[2] = (uint8_t)((in[2] * a + 127u) / 255u);
        out[3] = (uint8_t)a;
    }
}

/* Where each tile's picture shows in the scene: a box round every triangle
 * that takes a texel from it, in any layer, or touches one (its edges round
 * down). A tree turns round its pivot to the light, so its box is what it
 * may sweep. What throws no shadow (11, the void under a front rim) has no
 * part in it. An empty box has lo above hi. */
static void MeasureTiles(Scene *scene) {
    const Lufia2Hd2dTown *town = &scene->town;
    const int wide = (int)town->tiles_wide, high = (int)town->tiles_high;
    const size_t tiles = (size_t)wide * (size_t)high;
    const size_t stride = LUFIA2_HD2D_TOWN_FLOATS;
    float *box = (float *)malloc(tiles * 6u * sizeof(float));
    scene->tile_box = box;
    if (!box)
        return;
    for (size_t t = 0; t < tiles; t++)
        for (int k = 0; k < 3; k++) {
            box[t * 6u + (size_t)k] = 1e9f;
            box[t * 6u + 3u + (size_t)k] = -1e9f;
        }
    for (int part = 0; part < 2; part++) {
        const float *v = part ? scene->casters : scene->v;
        const unsigned count = part ? scene->cast_count : town->surface_from;
        for (unsigned i = 0; v && i + 2u < count; i += 3u, v += 3u * stride) {
            const int kind = (int)(v[9] + 0.5f);
            if (kind == 11)
                continue;
            float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
            float u0 = 1e9f, u1 = -1e9f, v0 = 1e9f, v1 = -1e9f;
            for (unsigned c = 0; c < 3u; c++) {
                const float *p = v + c * stride;
                float at[3] = {p[0], p[1], p[2]}, sweep = 0.0f;
                if (kind == LUFIA2_HD2D_TOWN_SPRITE) {
                    sweep = fabsf(p[0] - p[6]);
                    at[0] = p[6];
                    at[2] = p[8];
                }
                for (int k = 0; k < 3; k++) {
                    const float past = k == 1 ? 0.0f : sweep;
                    lo[k] = fminf(lo[k], at[k] - past);
                    hi[k] = fmaxf(hi[k], at[k] + past);
                }
                u0 = fminf(u0, p[3]);
                u1 = fmaxf(u1, p[3]);
                v0 = fminf(v0, p[4]);
                v1 = fmaxf(v1, p[4]);
            }
            int tx0 = (int)floorf((u0 - 1.0f) / 8.0f);
            int tx1 = (int)floorf((u1 + 1.0f) / 8.0f);
            int ty0 = (int)floorf((v0 - 1.0f) / 8.0f);
            int ty1 = (int)floorf((v1 + 1.0f) / 8.0f);
            if (tx0 < 0) tx0 = 0;
            if (ty0 < 0) ty0 = 0;
            if (tx1 >= wide) tx1 = wide - 1;
            if (ty1 >= high) ty1 = high - 1;
            for (int ty = ty0; ty <= ty1; ty++)
                for (int tx = tx0; tx <= tx1; tx++) {
                    float *b = box + ((size_t)ty * (size_t)wide +
                                      (size_t)tx) * 6u;
                    for (int k = 0; k < 3; k++) {
                        if (lo[k] < b[k]) b[k] = lo[k];
                        if (hi[k] > b[3 + k]) b[3 + k] = hi[k];
                    }
                }
        }
    }
}

/* Where the scenes are looked for: NULL for nowhere but in the models. */
static const char *Scenes(void) {
    const char *directory = getenv("LUFIA2_HD2D_TOWN3D");
    return directory && *directory ? directory : NULL;
}

float Lufia2Hd2dTownRound(const Lufia2Hd2dTown *town, float x, float y,
                          float z) {
    /* The nearest tower's drum at that height; between two, between. */
    const float *at = NULL, *over = NULL;
    for (unsigned i = 0; i < town->round_count; i++) {
        const float *d = town->round[i];
        if (at && d[0] != at[0]) {
            if (fabsf(x - d[0]) - d[1] >= fabsf(x - at[0]) - at[1])
                break;
            at = over = NULL;
        }
        if (at && y >= at[2])
            continue;
        over = at;
        at = d;
    }
    if (!at)
        return 0.0f;
    float half = at[1];
    if (over && y > at[3])
        half += (over[1] - half) * fminf((y - at[3]) / (over[2] - at[3]), 1.0f);
    const float deep = at[5], out = z - at[4];
    const float r = fmaxf(half + out, 1.0f);
    const float across = fminf(fabsf(x - at[0]), r);
    const float s = sqrtf(r * r - across * across);
    return z - (at[4] - deep * half + deep * s +
                (1.0f - deep) * fmaxf(out, -half) * fminf(s / 16.0f, 1.0f));
}

bool Lufia2Hd2dTownWanted(void) {
    const char *scenes = Scenes();
    return !scenes || strcmp(scenes, "0") != 0;
}

/* The file for a map: a scene in the folder named for them, or else the
 * model that comes with the game. False without either. */
static bool ScenePath(char *path, size_t size, unsigned map_id) {
    if (!Lufia2Hd2dTownWanted())
        return false;
    struct stat info;
    const char *scenes = Scenes();
    if (scenes) {
        snprintf(path, size, "%s/map_%02X.l2t3", scenes, map_id);
        if (stat(path, &info) == 0)
            return true;
    }
    snprintf(path, size, "%s/map_%02X.l2m", Lufia2Hd2dObjectsDirectory(),
             map_id);
    return stat(path, &info) == 0;
}

/* ---- the loader's thread -------------------------------------------- */

/* Reads a file through and drops it, a block at a time, while nothing else
 * is asked. Returns with the lock held, as it was called. */
static void Warm(int map_id) {
    static long long warmed;
    char path[1200];
    if (s_loader.warmed[map_id] ||
        !ScenePath(path, sizeof path, (unsigned)map_id))
        return;
    s_loader.warmed[map_id] = true;
    SDL_UnlockMutex(s_loader.lock);
    FILE *f = warmed < kWarmLimit ? fopen(path, "rb") : NULL;
    uint8_t *block = f ? (uint8_t *)malloc(WARM_BLOCK) : NULL;
    bool more = block != NULL;
    SDL_LockMutex(s_loader.lock);
    while (more && !s_loader.quit) {
        bool wanted = false;
        for (unsigned i = 0; i < SCENES; i++)
            wanted = wanted || s_scene[i].state == SCENE_ASKED;
        if (wanted)
            break;
        SDL_UnlockMutex(s_loader.lock);
        const size_t got = fread(block, 1, WARM_BLOCK, f);
        warmed += (long long)got;
        more = got == WARM_BLOCK;
        SDL_LockMutex(s_loader.lock);
    }
    free(block);
    if (f)
        fclose(f);
}

static void LoadAsked(Scene *scene) {
    scene->state = SCENE_LOADING;
    SDL_UnlockMutex(s_loader.lock);
    const bool ok = Load(scene);
    SDL_LockMutex(s_loader.lock);
    scene->town.content = ok ? ++s_loader.contents : 0u;
    scene->state = ok ? SCENE_READY : SCENE_BAD;
    SDL_BroadcastCondition(s_loader.done);
}

static int SDLCALL Loader(void *unused) {
    (void)unused;
    SDL_LockMutex(s_loader.lock);
    while (!s_loader.quit) {
        Scene *next = NULL;
        for (unsigned i = 0; i < SCENES; i++)
            if (s_scene[i].state == SCENE_ASKED &&
                (!next || (int32_t)(s_scene[i].used - next->used) > 0))
                next = &s_scene[i];
        if (next) {
            LoadAsked(next);
        } else if (s_loader.warm_count) {
            Warm(s_loader.warm[--s_loader.warm_count]);
        } else {
            SDL_WaitCondition(s_loader.asked, s_loader.lock);
        }
    }
    SDL_UnlockMutex(s_loader.lock);
    return 0;
}

/* Starts the thread on first use. Without one everything is loaded where
 * it is asked, as it is then waited for. */
static bool LoaderRuns(void) {
    if (s_loader.thread)
        return true;
    if (s_loader.failed)
        return false;
    s_loader.failed = true;
    s_loader.quit = false;
    s_loader.lock = SDL_CreateMutex();
    s_loader.asked = SDL_CreateCondition();
    s_loader.done = SDL_CreateCondition();
    if (s_loader.lock && s_loader.asked && s_loader.done)
        s_loader.thread = SDL_CreateThread(Loader, "hd2d scenes", NULL);
    s_loader.failed = s_loader.thread == NULL;
    return !s_loader.failed;
}

static void Lock(void) {
    if (s_loader.thread)
        SDL_LockMutex(s_loader.lock);
}

static void Unlock(void) {
    if (s_loader.thread)
        SDL_UnlockMutex(s_loader.lock);
}

static SceneState StateOf(const Scene *scene) {
    Lock();
    const SceneState state = scene->state;
    Unlock();
    return state;
}

/* Until the scene is loaded, or could not be. */
static void Await(Scene *scene) {
    if (!s_loader.thread) {
        if (scene->state == SCENE_ASKED) {
            const bool ok = Load(scene);
            scene->town.content = ok ? ++s_loader.contents : 0u;
            scene->state = ok ? SCENE_READY : SCENE_BAD;
        }
        return;
    }
    SDL_LockMutex(s_loader.lock);
    while (scene->state == SCENE_ASKED || scene->state == SCENE_LOADING)
        SDL_WaitCondition(s_loader.done, s_loader.lock);
    SDL_UnlockMutex(s_loader.lock);
}

/* The scene of a map as its file is now, if it is held or on its way. */
static Scene *Held(unsigned map_id, long long stamp, long long size) {
    for (unsigned i = 0; i < SCENES; i++) {
        Scene *scene = &s_scene[i];
        if (StateOf(scene) != SCENE_FREE && scene->map_id == (int)map_id &&
            scene->stamp == stamp && scene->size == size)
            return scene;
    }
    return NULL;
}

/* Has a map's scene loaded, in the room of the one longest unused. */
static Scene *Ask(unsigned map_id, const char *path, long long stamp,
                  long long size) {
    LoaderRuns();
    Scene *room = NULL;
    for (unsigned i = 0; i < SCENES; i++) {
        Scene *scene = &s_scene[i];
        if (scene == s_kept.shown || scene == s_kept.coming ||
            scene == s_kept.again)
            continue;
        if (StateOf(scene) == SCENE_FREE) {
            room = scene;
            break;
        }
        if (!room || (int32_t)(scene->used - room->used) < 0)
            room = scene;
    }
    Lock();
    if (room->state == SCENE_ASKED)
        room->state = SCENE_FREE;        /* no longer wanted */
    Unlock();
    Await(room);
    Forget(room);
    room->map_id = (int)map_id;
    room->stamp = stamp;
    room->size = size;
    room->used = ++s_kept.clock;
    snprintf(room->path, sizeof room->path, "%s", path);
    Lock();
    room->state = SCENE_ASKED;
    if (s_loader.thread)
        SDL_SignalCondition(s_loader.asked);
    Unlock();
    return room;
}

/* The files of the maps round this one, each once, the nearest first. */
static void WarmRound(unsigned map_id) {
    if (!s_loader.thread || map_id > 255u)
        return;
    Lock();
    s_loader.warmed[map_id] = true;
    s_loader.warm_count = 0;
    for (int far = WARM_REACH; far > 0; far--)     /* taken from the end */
        for (int side = -1; side <= 1; side += 2) {
            const int id = (int)map_id + side * far;
            if (id >= 1 && id <= 255 && !s_loader.warmed[id])
                s_loader.warm[s_loader.warm_count++] = id;
        }
    SDL_SignalCondition(s_loader.asked);
    Unlock();
}

void Lufia2Hd2dTownAhead(unsigned map_id) {
    if (!map_id || (int)map_id == s_kept.map_id) {
        s_kept.coming_id = -1;
        s_kept.coming = NULL;
        return;
    }
    if ((int)map_id == s_kept.coming_id)
        return;
    s_kept.coming_id = (int)map_id;
    s_kept.coming = NULL;
    char path[1200];
    long long stamp = 0, size = 0;
    if (!ScenePath(path, sizeof path, map_id) || !Stamp(path, &stamp, &size) ||
        !LoaderRuns())
        return;
    s_kept.coming = Held(map_id, stamp, size);
    if (!s_kept.coming)
        s_kept.coming = Ask(map_id, path, stamp, size);
    s_kept.coming->used = ++s_kept.clock;
}

const Lufia2Hd2dTown *Lufia2Hd2dTownComing(void) {
    return s_kept.coming && StateOf(s_kept.coming) == SCENE_READY
               ? &s_kept.coming->town : NULL;
}

void Lufia2Hd2dTownShutdown(void) {
    if (s_loader.thread) {
        SDL_LockMutex(s_loader.lock);
        s_loader.quit = true;
        SDL_BroadcastCondition(s_loader.asked);
        SDL_UnlockMutex(s_loader.lock);
        SDL_WaitThread(s_loader.thread, NULL);
    }
    SDL_DestroyCondition(s_loader.asked);
    SDL_DestroyCondition(s_loader.done);
    SDL_DestroyMutex(s_loader.lock);
    memset(&s_loader, 0, sizeof s_loader);
    for (unsigned i = 0; i < SCENES; i++) {
        Forget(&s_scene[i]);
        s_scene[i].state = SCENE_FREE;
    }
    s_kept.map_id = s_kept.coming_id = -1;
    s_kept.shown = s_kept.coming = s_kept.again = NULL;
}

/* Puts a loaded scene (NULL: none) in place for the map shown. */
static const Lufia2Hd2dTown *Show(unsigned map_id, Scene *scene) {
    s_kept.map_id = (int)map_id;
    s_kept.shown = scene && StateOf(scene) == SCENE_READY ? scene : NULL;
    s_kept.again = NULL;
    s_kept.coming = NULL;
    s_kept.coming_id = -1;
    if (scene)
        scene->used = ++s_kept.clock;
    if (s_kept.shown) {
        s_kept.shown->town.generation = ++s_kept.generation;
        fprintf(stderr, "[hd2d] map %02X: 3D town, %u triangles, from %s\n",
                map_id, scene->town.vertices / 3u, scene->path);
    } else if (scene) {
        fprintf(stderr, "[hd2d] map %02X: cannot read %s\n", map_id,
                scene->path);
    }
    return s_kept.shown ? &s_kept.shown->town : NULL;
}


const Lufia2Hd2dTown *Lufia2Hd2dTownFor(unsigned map_id) {
    const bool same = s_kept.map_id == (int)map_id;
    if (same && s_kept.again) {
        /* The file has changed: the new scene takes over once it is loaded. */
        const SceneState state = StateOf(s_kept.again);
        if (state == SCENE_READY || (state == SCENE_BAD && !s_kept.shown))
            return Show(map_id, s_kept.again);
        if (state == SCENE_BAD)          /* half written, maybe: look again */
            s_kept.again = NULL;
    }
    if (same && ++s_kept.since_check < CHECK_EVERY)
        return s_kept.shown ? &s_kept.shown->town : NULL;
    s_kept.since_check = 0;

    char path[1200];
    long long stamp = 0, size = 0;
    if (!ScenePath(path, sizeof path, map_id) ||
        !Stamp(path, &stamp, &size))
        return Show(map_id, NULL);
    Scene *scene = Held(map_id, stamp, size);
    if (same) {
        if (!scene)
            scene = Ask(map_id, path, stamp, size);
        if (scene != s_kept.shown && StateOf(scene) != SCENE_BAD)
            s_kept.again = scene;
        return s_kept.shown ? &s_kept.shown->town : NULL;
    }
    const uint64_t since = Lufia2Hd2dPerfNow();
    if (!scene)
        scene = Ask(map_id, path, stamp, size);
    Await(scene);
    Lufia2Hd2dPerfAdd(LUFIA2_HD2D_PERF_LOAD, since);
    const Lufia2Hd2dTown *town = Show(map_id, scene);
    WarmRound(map_id);
    return town;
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

/* The pixels of the full picture that give light, with where the scene
 * shows them; those it does not show are left out. False without memory. */
static bool FindSeen(Scene *scene) {
    const Lufia2Hd2dTown *town = &scene->town;
    if (town->textures <= LIGHT_FULL_PICTURE)
        return true;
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
        return false;
    }
    unsigned wanted = 0;
    for (int v = 0; v < high; v++)
        for (int u = 0; u < wide; u++) {
            const size_t at = (size_t)v * (size_t)wide + (size_t)u;
            slot[at] = -1;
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
        return false;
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

    scene->seen.pixel = (LightPixel *)malloc((size_t)wanted *
                                             sizeof(LightPixel));
    unsigned count = 0;
    for (size_t at = 0; scene->seen.pixel && at < texels; at++) {
        const float *keep = slot[at] < 0 ? NULL
                                         : front + (size_t)slot[at] * 4u;
        if (!keep || keep[0] < -1e8f) {
            slot[at] = -1;
            continue;
        }
        LightPixel *pixel = &scene->seen.pixel[count];
        pixel->at = (int32_t)at;
        pixel->kind = want[at];
        pixel->fire = fire_of[at];
        memcpy(pixel->point, keep + 1, sizeof pixel->point);
        slot[at] = (int32_t)count++;
    }
    free(front);
    free(want);
    free(fire_of);
    if (!scene->seen.pixel) {
        free(slot);
        return false;
    }
    scene->seen.index = slot;
    scene->seen.count = count;
    return true;
}

unsigned Lufia2Hd2dTownLights(const Lufia2Hd2dTown *town,
                              const uint8_t *hidden, unsigned cells_wide,
                              unsigned cells_high, Lufia2Hd2dTownLight *out,
                              unsigned max) {
    if (!town || !out || !max || !town->seen || !town->seen->count)
        return 0;
    const int wide = (int)town->tex_w, high = (int)town->tex_h;
    const LightPixel *pixel = town->seen->pixel;
    const int32_t *index = town->seen->index;
    const unsigned pixels = town->seen->count;
    uint8_t *taken = (uint8_t *)malloc(pixels);  /* or another room's */
    uint32_t *queue = (uint32_t *)malloc((size_t)pixels * sizeof(uint32_t));
    if (!taken || !queue) {
        free(taken);
        free(queue);
        return 0;
    }
    for (unsigned i = 0; i < pixels; i++)
        taken[i] = CellHidden(hidden, cells_wide, cells_high,
                              pixel[i].at % wide, pixel[i].at / wide);

    /* Panes: each run of them, side by side in the picture, is a window.
     * Flames: all of a fireplace's are one fire. */
    Lufia2Hd2dTownLight found[64];
    unsigned count = 0;
    for (unsigned start = 0; start < pixels; start++) {
        if (taken[start])
            continue;
        const unsigned kind = pixel[start].kind;
        Lufia2Hd2dTownLight light = {
            kind == CLASS_FLAME ? LUFIA2_HD2D_LIGHT_FLAME
                                : LUFIA2_HD2D_LIGHT_WINDOW,
            {1e9f, 1e9f, 1e9f}, {-1e9f, -1e9f, -1e9f},
            {1e9f, 1e9f, -1e9f, -1e9f}, 0};
        unsigned head = 0, tail = 0;
        queue[tail++] = start;
        taken[start] = 1;
        while (head < tail) {
            const LightPixel *p = &pixel[queue[head++]];
            const int au = p->at % wide, av = p->at / wide;
            for (int k = 0; k < 3; k++) {
                light.lo[k] = fminf(light.lo[k], p->point[k]);
                light.hi[k] = fmaxf(light.hi[k], p->point[k]);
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
                const int32_t to =
                    index[(size_t)nv * (size_t)wide + (size_t)nu];
                if (to < 0 || taken[to] || pixel[to].kind != kind)
                    continue;
                taken[to] = 1;
                queue[tail++] = (uint32_t)to;
            }
            /* A fire's flames lie apart between the bars: join every other
             * flame pixel of the fireplace, and of that one only (two
             * braziers are two fires). */
            if (kind == CLASS_FLAME && head == tail) {
                for (unsigned o = 0; o < pixels; o++)
                    if (!taken[o] && pixel[o].kind == CLASS_FLAME &&
                        pixel[o].fire == pixel[start].fire) {
                        taken[o] = 1;
                        queue[tail++] = o;
                    }
            }
        }
        const unsigned least =
            kind == CLASS_FLAME ? LIGHT_MIN_FLAME : LIGHT_MIN_PANE;
        if (light.pixels >= least && count < sizeof found / sizeof found[0])
            found[count++] = light;
    }
    free(queue);
    free(taken);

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

/* ---- where a frame's time goes -------------------------------------- */

static struct {
    bool asked, finishes;
    FILE *file;
    uint64_t part[LUFIA2_HD2D_PERF_PARTS];
} s_perf;

bool Lufia2Hd2dPerfActive(void) {
    if (!s_perf.asked) {
        s_perf.asked = true;
        const char *path = getenv("LUFIA2_HD2D_PERF");
        if (path && *path)
            s_perf.file = fopen(path, "w");
        if (s_perf.file)
            fprintf(s_perf.file, "number,map,frame,guest,capture,present,load,"
                                 "town,sun,room,lights,patch,ahead,silent\n");
        s_perf.finishes =
            s_perf.file && getenv("LUFIA2_HD2D_PERF_FINISH") != NULL;
    }
    return s_perf.file != NULL;
}

bool Lufia2Hd2dPerfFinishes(void) {
    return Lufia2Hd2dPerfActive() && s_perf.finishes;
}

uint64_t Lufia2Hd2dPerfNow(void) {
    return Lufia2Hd2dPerfActive() ? SDL_GetTicksNS() : 0u;
}

void Lufia2Hd2dPerfAdd(Lufia2Hd2dPerfPart part, uint64_t from) {
    if (from)
        s_perf.part[part] += SDL_GetTicksNS() - from;
}

void Lufia2Hd2dPerfFrame(uint32_t frame, uint64_t silent) {
    if (!Lufia2Hd2dPerfActive())
        return;
    fprintf(s_perf.file, "%u,%02X", (unsigned)frame,
            (unsigned)(s_kept.map_id & 0xff));
    for (unsigned k = 0; k < LUFIA2_HD2D_PERF_PARTS; k++)
        fprintf(s_perf.file, ",%.2f", (double)s_perf.part[k] / 1e6);
    fprintf(s_perf.file, ",%llu\n", (unsigned long long)silent);
    fflush(s_perf.file);
    memset(s_perf.part, 0, sizeof s_perf.part);
}
