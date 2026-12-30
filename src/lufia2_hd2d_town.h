#ifndef LUFIA2_HD2D_TOWN_H
#define LUFIA2_HD2D_TOWN_H

#include <stdbool.h>
#include <stdint.h>

/* A town built in real 3D.
 *
 * Off line, `dev/town3d/build_town.py` turns a map and its drawn objects
 * into a mesh textured with the map's own tiles: houses with roofs and
 * backs, trees, a canal with water. It is checked against the game: seen
 * through the game's own oblique projection the mesh is the map's picture,
 * pixel for pixel. Such a scene is made from the ROM, so it is never part
 * of the repository; it is looked for, as `map_XX.l2t3` (XX the map number
 * in hex), in the folder `LUFIA2_HD2D_TOWN3D` names. Without one a map is
 * staged as before.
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

typedef struct Lufia2Hd2dTown {
    unsigned map_id;
    unsigned tiles_wide, tiles_high;
    /* `textures` layers of `tex_w` x `tex_h` RGBA8, straight alpha. */
    unsigned textures, tex_w, tex_h;
    const uint8_t *texels;
    /* Triangles; those from `surface_from` on are the water surface. */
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
    float lo[3], hi[3];          /* bounds of all vertices */
    /* Changes whenever the scene is (re)loaded. */
    uint32_t generation;
} Lufia2Hd2dTown;

/* The 3D scene of a map, or NULL when there is none. Loaded on first use
 * and again when its file changes; valid until the next call. */
const Lufia2Hd2dTown *Lufia2Hd2dTownFor(unsigned map_id);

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

#endif
