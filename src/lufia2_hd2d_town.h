#ifndef LUFIA2_HD2D_TOWN_H
#define LUFIA2_HD2D_TOWN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A town built in real 3D.
 *
 * Off line, `dev/town3d/build_town.py` turns a map and its drawn objects
 * into a mesh textured with the map's own tiles: houses with roofs and
 * backs, trees, a canal with water. It is checked against the game: seen
 * through the game's own oblique projection the mesh is the map's picture,
 * pixel for pixel. Such a scene holds the game's graphics, so it is never
 * part of the repository. What is, is a model without them, `map_XX.l2m` (XX
 * the map number in hex) in assets/hd2d, from which the game makes the scene
 * with the player's own ROM (lufia2_hd2d_model.h). While working on a map its
 * scene, `map_XX.l2t3` in the folder `LUFIA2_HD2D_TOWN3D` names, goes before
 * its model. Without either a map is staged as before.
 *
 * Units are map pixels: x east, y up, z south. A point (x, y, z) is drawn
 * by the game at map column x and map row z - y. */

enum {
    /* Floats a vertex: position, texel (u, v), texture layer, normal (or,
     * for a sprite, its pivot; for the water surface, its flow), kind. */
    LUFIA2_HD2D_TOWN_FLOATS = 10,
};

/* What a vertex belongs to; the renderer lights each its own way. */
enum {
    LUFIA2_HD2D_TOWN_DRAWN = 0,
    LUFIA2_HD2D_TOWN_MADE,
    LUFIA2_HD2D_TOWN_GROUND,
    LUFIA2_HD2D_TOWN_FLOOR,
    LUFIA2_HD2D_TOWN_PITWALL,
    LUFIA2_HD2D_TOWN_FOREST_TOP,
    LUFIA2_HD2D_TOWN_FOREST_SIDE,
    LUFIA2_HD2D_TOWN_SPRITE,     /* turns round its pivot to the eye */
    LUFIA2_HD2D_TOWN_WATER,      /* the drawn water, under the surface */
    LUFIA2_HD2D_TOWN_SURFACE,    /* the moving, see-through surface */
};

/* Added to the kind of furniture the party walks over, as the game lets it
 * over a stool: drawn after the rest, under every sprite, and hiding none. */
enum { LUFIA2_HD2D_TOWN_WALK = 16 };

/* Added to the kind of a wall between two rooms of a house: the back wall
 * of the room in front, and the front wall of the room behind it. While the
 * party stands behind it, it is cut down to the low rim every room has in
 * front (the builder's "behind"). */
enum { LUFIA2_HD2D_TOWN_BEHIND = 32 };

/* Added to the kind of the top of a dungeon's front wall, which is as high as
 * the others there (64 is a low front rim's). */
enum { LUFIA2_HD2D_TOWN_FRONT = 128 };

enum { LUFIA2_HD2D_TOWN_FLOOD = 10, LUFIA2_HD2D_TOWN_FLOODS = 64 };

typedef struct Lufia2Hd2dTown {
    unsigned map_id;
    unsigned tiles_wide, tiles_high;
    /* `textures` layers of `tex_w` x `tex_h` RGBA8, straight alpha. */
    unsigned textures, tex_w, tex_h;
    const uint8_t *texels;
    /* Triangles; those from `surface_from` on are the water surface,
     * which is not drawn: water is the drawn tiles alone. */
    unsigned vertices, surface_from;
    const float *v;
    /* Whether any triangle is furniture walked over (LUFIA2_HD2D_TOWN_WALK). */
    bool has_walk;
    /* The map as the scene was built from it, `tiles_wide` x `tiles_high`
     * row by row (NULL for a scene without it): the lower and the upper
     * layer's tilemap word of each tile, and a byte whose bit k says that
     * texture k shows the picture there as drawn. Where the game's map
     * shows another tile -- a door that opened, a chest -- such a tile is
     * drawn anew. */
    const uint16_t *tile_lower, *tile_upper;
    const uint8_t *tile_drawn;
    /* Where a sprite stands raised (a podium): `stand_count` boxes of five
     * numbers, map columns x0..x1 and picture rows r0..r1 (ends excluded)
     * and the height h of the floor there. A sprite whose feet end in such
     * a box stands h higher, moved along the game's line of sight so that
     * the game's view does not change. NULL without them. */
    const int16_t *stands;
    unsigned stand_count;
    /* Those of them that are bridges, under which one can walk. */
    const int16_t *bridges;
    unsigned bridge_count;
    /* What only throws shadow, never drawn: `cast_count` vertices of
     * LUFIA2_HD2D_TOWN_FLOATS, triangles. The front wall a room's front
     * rim stands for, at its full height, so the light from the front left
     * leaves the band along it in shade as the drawn shadow did. NULL
     * without them. */
    const float *casters;
    unsigned cast_count;
    /* A room's doors, four floats each: the opening's x0 and x1, the z of
     * its outer end and how deep the doorway is (as far in as its floor is
     * lit in full). An open door is a light: daylight falls in through it
     * as a cone that breaks the shade along the front wall, the same to
     * both sides. NULL without them. */
    const float *doors;
    unsigned door_count;
    /* What the map draws burning, a picture box each (u0, v0, u1, v1, ends
     * excluded): a hearth, a brazier, a candle, a torch on a wall. The game
     * lights each as a fire of its own from the flame pixels in its box.
     * NULL without them. */
    const int16_t *fires;
    unsigned fire_count;
    /* How many cells of land the scene adds past each edge of the map
     * (west, east, north, south): the margin the widescreen room data
     * extends, built on. The land beyond starts past it. 0 without it. */
    unsigned band[4];
    /* Texels kept see-through while a tile shows given words (the
     * background a thing's drawing paints round it: the corners of a lever
     * stone, in each look of the lever): `cut_count` entries of 16 bytes,
     * the tile's column and row, the lower and the upper word (u16 each,
     * little-endian), then eight bytes, bit x of byte y a texel cut out.
     * The scene is built with them cut where it shows its own words; the
     * game keeps them see-through when it draws such a tile anew. NULL
     * without them. */
    const uint8_t *cuts;
    unsigned cut_count;
    /* Things the party pushes about (a pillar), drawn on the upper layer:
     * four numbers each, the tile column and row where they were when the
     * scene was built, and how many tiles wide and high. The scene has
     * nothing of them; the game draws them upright, as sprites, wherever
     * the map shows those tiles. NULL without them. */
    const uint16_t *uprights;
    unsigned upright_count;
    /* Water the party raises and lowers (a cave's lever): boxes of ten
     * numbers, LUFIA2_HD2D_TOWN_FLOOD each. Map tiles x0, y0 to x1, y1
     * (ends excluded) of a channel that lies deep as the scene was built
     * and full, level with the floor, once the map shows a tile otherwise
     * in the box of the next four; then 1 where the full channel shows
     * water and 0 where it shows something else (an edge, a bridge); then
     * nothing. NULL without them. */
    const uint16_t *floods;
    unsigned flood_count;
    /* The outside of a tower, built round (RND1): `round_count` drums of
     * six floats, one tower after another, each from the top down: the map
     * column of the axis, the radius, the heights it goes from and to, the
     * z of its front and how deep it is for its width (1 a circle). What
     * was drawn flat went back onto it (Lufia2Hd2dTownRound), and so must
     * what the game adds. 0 without it. */
    float round[16][6];
    unsigned round_count;
    float lo[3], hi[3];          /* bounds of all vertices */
    /* Made when the scene is loaded: the pictures premultiplied (NULL if
     * there was no room for them); per tile the box, lo then hi, of all the
     * scene shows of its picture, for what throws shadow (NULL without the
     * tiles' words); and the pixels that give light. */
    const uint8_t *ready_texels;
    const float *tile_box;
    const struct Lufia2Hd2dTownSeen *seen;
    /* Changes whenever the scene comes up, (re)loaded or not. */
    uint32_t generation;
    /* What was loaded: the same for as long as the scene is kept, also
     * while other maps are shown. Never 0. */
    uint32_t content;
} Lufia2Hd2dTown;

/* `texels` RGBA8 pixels, colour times alpha. */
void Lufia2Hd2dTownPremultiply(uint8_t *out, const uint8_t *in,
                               size_t texels);

/* The 3D scene of a map, or NULL when there is none. Loaded on first use,
 * unless it was asked for ahead or is still held; when its file changes the
 * scene shown stays until the new one is loaded. Valid until the next call. */
const Lufia2Hd2dTown *Lufia2Hd2dTownFor(unsigned map_id);

/* Says which map comes next, every frame (the one shown, or 0, for none):
 * its scene is loaded on a thread of its own while the game still fades the
 * old one out. Coming is that scene once it is there, else NULL; for the
 * renderer, which gets it to the GPU a piece a frame. All on the thread
 * that calls TownFor. */
void Lufia2Hd2dTownAhead(unsigned map_id);

/* How far back a round tower's outside lies at column x, height y, for what
 * would be at z on a flat one; 0 elsewhere. */
float Lufia2Hd2dTownRound(const Lufia2Hd2dTown *town, float x, float y,
                          float z);

/* False when LUFIA2_HD2D_TOWN3D is 0: no map in 3D. */
bool Lufia2Hd2dTownWanted(void);
const Lufia2Hd2dTown *Lufia2Hd2dTownComing(void);

/* Ends the thread and lets go of every scene. */
void Lufia2Hd2dTownShutdown(void);

/* Inside a house no sun shines: daylight comes in through the windows
 * drawn in its walls, and a fire that is drawn burning gives a warm light
 * of its own. */
enum {
    LUFIA2_HD2D_LIGHT_WINDOW = 0,
    LUFIA2_HD2D_LIGHT_FLAME,
};

typedef struct Lufia2Hd2dTownLight {
    unsigned kind;
    /* Where it is in the scene: a window's pane, which faces south into
     * the room, or the flames. */
    float lo[3], hi[3];
    /* Its picture: u0, v0, u1, v1, exclusive ends. */
    float uv[4];
    /* Of a window, the number of pane pixels. */
    unsigned pixels;
} Lufia2Hd2dTownLight;

/* The lights of the rooms shown: those whose picture lies in no cell that
 * `hidden` (a byte a cell of the map, `cells_wide` by `cells_high`, not
 * zero for another room's) marks. Writes at most `max`, the fires first,
 * then the largest windows, and returns how many.
 *
 * TEMPORARY: the scene file holds no lights yet. Until the builder writes
 * them into it, windows are found in the scene's own
 * pictures, panes of glass on the upright faces that look south, and fires
 * come from a short list of drawn fireplaces kept in lufia2_hd2d_town.c,
 * each lit only where its picture shows flame. */
unsigned Lufia2Hd2dTownLights(const Lufia2Hd2dTown *town,
                              const uint8_t *hidden, unsigned cells_wide,
                              unsigned cells_high, Lufia2Hd2dTownLight *out,
                              unsigned max);

/* Where the time of a frame goes, for hunting hitches: inactive unless
 * LUFIA2_HD2D_PERF names a file, which gets a line a frame, milliseconds
 * by part. With LUFIA2_HD2D_PERF_FINISH set the drawing parts wait for the
 * GPU, so that its share counts too. */
typedef enum Lufia2Hd2dPerfPart {
    LUFIA2_HD2D_PERF_FRAME = 0,  /* guest frame, capture and present */
    LUFIA2_HD2D_PERF_GUEST,      /* the game's own frame */
    LUFIA2_HD2D_PERF_CAPTURE,    /* the frame for HD-2D (EndFrame) */
    LUFIA2_HD2D_PERF_PRESENT,
    LUFIA2_HD2D_PERF_LOAD,       /* the scene file, on this thread */
    LUFIA2_HD2D_PERF_TOWN,       /* EnsureTown */
    LUFIA2_HD2D_PERF_SUN,        /* EnsureSun */
    LUFIA2_HD2D_PERF_ROOM,       /* EnsureRoom */
    LUFIA2_HD2D_PERF_LIGHTS,     /* of that, finding the lights */
    LUFIA2_HD2D_PERF_PATCH,      /* PatchTown */
    LUFIA2_HD2D_PERF_AHEAD,      /* made ready before it is shown */
    LUFIA2_HD2D_PERF_PARTS,
} Lufia2Hd2dPerfPart;

bool Lufia2Hd2dPerfActive(void);
bool Lufia2Hd2dPerfFinishes(void);
/* Now, for PerfAdd; 0 while inactive. */
uint64_t Lufia2Hd2dPerfNow(void);
void Lufia2Hd2dPerfAdd(Lufia2Hd2dPerfPart part, uint64_t from);
/* Ends the line of a frame; `silent`, the sound frames the output has gone
 * without so far. */
void Lufia2Hd2dPerfFrame(uint32_t frame, uint64_t silent);

/* Whether a map tile lies in a channel whose water rises and falls. */
static inline bool Lufia2Hd2dTownFloods(const Lufia2Hd2dTown *town, int tx,
                                        int ty) {
    for (unsigned i = 0; i < town->flood_count; i++) {
        const uint16_t *b = town->floods + (size_t)i * LUFIA2_HD2D_TOWN_FLOOD;
        if (tx >= b[0] && ty >= b[1] && tx < b[2] && ty < b[3])
            return true;
    }
    return false;
}

#endif
