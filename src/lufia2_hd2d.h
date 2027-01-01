#ifndef LUFIA2_HD2D_H
#define LUFIA2_HD2D_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* HD-2D presentation.
 *
 * The software PPU keeps drawing the authentic frame. While a scene that is
 * staged here owns the screen it additionally exports each layer in
 * isolation, through the runner's host-overlay extraction, so the presenter
 * can rebuild the picture as a lit, depth-sorted diorama instead of one flat
 * image:
 *
 *   capture (lufia2_hd2d.c)        PPU layers, raster state, game records
 *   scene   (lufia2_hd2d_scene.c)  world picture, actors, interface overlay
 *   render  (lufia2_hd2d_gl.c)     OpenGL passes
 *
 * Battle is a room: a backdrop and a floor read off one picture. The world
 * map is a ground plane: the Mode 7 plane itself, looked at from a tilted
 * camera instead of straight down. A town or a dungeon is a ground plane too,
 * the map's two tile layers, with whatever the game draws over its sprites
 * stood up on it.
 *
 * Only the capture knows the PPU; the scene builder and the renderer work on
 * the plain structures below, so a recorded frame replays without the game.
 * Guest state is left alone but for one thing, described at
 * Lufia2Hd2dInstallHooks. With the feature off no surface is bound and the
 * PPU output is byte-identical. */

enum {
    LUFIA2_HD2D_BG1 = 0,
    LUFIA2_HD2D_BG2,
    LUFIA2_HD2D_BG3,
    LUFIA2_HD2D_OBJ,
    LUFIA2_HD2D_LAYERS,

    LUFIA2_HD2D_NATIVE_WIDTH = 256,
    LUFIA2_HD2D_HEIGHT = 224,
    LUFIA2_HD2D_JUMP_SLOTS = 0x28,
    LUFIA2_HD2D_MAX_WIDTH = 800,
    LUFIA2_HD2D_OAM_SLOTS = 128,
    LUFIA2_HD2D_ENEMIES = 6,
    LUFIA2_HD2D_MAX_ACTORS = 48,

    /* Mode 7: 256 characters of 8x8 palette indices, laid out as the PPU
     * addresses them, and a 256-colour palette. */
    LUFIA2_HD2D_PLANE_CHAR_BYTES = 128 * 128,
    LUFIA2_HD2D_PLANE_COLOURS = 256,

    /* The field: a window of the map in 8x8 tiles, wider and taller than
     * the picture, and all of VRAM for its characters. */
    LUFIA2_HD2D_FIELD_MAX_WIDE = 128,
    LUFIA2_HD2D_FIELD_MAX_HIGH = 56,
    /* Tiles of a far view behind a map (Lufia2Hd2dField's `far`). */
    LUFIA2_HD2D_FAR_WIDE = 80,
    LUFIA2_HD2D_FAR_HIGH = 30,
    LUFIA2_HD2D_VRAM_WORDS = 0x8000,

    /* How far past the frame the camera of a town built in 3D sees
     * (DrawTown: 40 degrees of pitch, 30 of view, the picture's width
     * across the screen). What it shows of the ground is a trapezoid: on a
     * 16:9 screen its top edge lies 137 rows north of the frame and reaches
     * 94 pixels past either side, and someone standing 21 rows below the
     * frame still shows a head at the bottom edge. With the picture
     * letterboxed on a 16:10 screen the camera stands further back: 166
     * rows and 36. While such a town is staged, or a map of rooms built in
     * 3D (the same camera), the game is asked for the actors in a window
     * this much larger than its screen: pixels beside the frame, half a
     * sprite included, and rows above and below the game's own window.
     * Those of a room not shown stay off the stage. */
    LUFIA2_HD2D_TOWN_BESIDE = 104,
    LUFIA2_HD2D_TOWN_ABOVE = 168,
    LUFIA2_HD2D_TOWN_BELOW = 40,
};

/* What the game's own map says of one tile of the field window. */
enum {
    /* Someone can stand on the tile's cell. */
    LUFIA2_HD2D_TILE_OPEN = 1 << 0,
    /* The cell is another room's, or lies outside the map. */
    LUFIA2_HD2D_TILE_HIDDEN = 1 << 1,
    /* The lower layer draws the cell with a block it also draws where one
     * can stand: floor, grass, street. */
    LUFIA2_HD2D_TILE_GROUND = 1 << 2,
    /* The lower layer tiles the map with this cell's block: a surface, like
     * forest canopy or paving, not a picture of one thing. */
    LUFIA2_HD2D_TILE_TEXTURE = 1 << 3,
    /* The lower layer's tile is one the game animates. */
    LUFIA2_HD2D_TILE_LIQUID = 1 << 4,
    /* Nothing stops a step from the tile's cell to the cell south of it. */
    LUFIA2_HD2D_TILE_THROUGH = 1 << 5,
    /* The upper layer's tile is one the map draws on its walls: on cells
     * nobody can stand on and whose ground is no floor. */
    LUFIA2_HD2D_TILE_WALL = 1 << 6,
};

/* What is being staged. Each kind has its own switch. */
typedef enum Lufia2Hd2dKind {
    LUFIA2_HD2D_BATTLE = 0,
    LUFIA2_HD2D_WORLD_MAP,
    /* Towns and dungeons. */
    LUFIA2_HD2D_MAP,
    LUFIA2_HD2D_KINDS,
} Lufia2Hd2dKind;

/* The Mode 7 plane the world map's flat picture is a window on. */
typedef struct Lufia2Hd2dPlane {
    /* Character number per 8x8 cell, row-major: the whole 512x512 world
     * when it could be rebuilt, else the 128x128 ring the PPU holds. The
     * plane wraps at its edges either way. */
    const uint8_t *tiles;
    unsigned tiles_wide, tiles_high;
    const uint8_t *chars;        /* LUFIA2_HD2D_PLANE_CHAR_BYTES */
    /* CGRAM as the game wrote it, BGR555; the frame's brightness applies. */
    uint16_t cgram[LUFIA2_HD2D_PLANE_COLOURS];
    /* The game's own terrain class for each 16x16 block of the plane, or
     * NULL when only the ring is known: $00 land, $20 forest, $30 sea, $40
     * mountain. It is what tells the renderer which ground stands tall. */
    const uint8_t *terrain;
    unsigned terrain_wide, terrain_high;
    /* Plane pixel under the picture's SNES x = 0, row 0. The picture shows
     * the plane one to one and unrotated; a frame that does not is not
     * captured. */
    float origin_x, origin_y;
} Lufia2Hd2dPlane;

/* The field map around the picture: both tile layers as the PPU would hold
 * them had its tilemaps been large enough, with what is needed to draw them
 * and to tell what on them stands. */
typedef struct Lufia2Hd2dField {
    /* Tilemap words -- character, palette, priority, flips -- row-major:
     * the lower layer is BG2, the upper BG1. */
    const uint16_t *lower, *upper;
    const uint8_t *facts;        /* LUFIA2_HD2D_TILE_* per tile */
    unsigned tiles_wide, tiles_high;
    /* Picture column and row of the window's first tile; negative where
     * the window reaches past the picture. */
    int origin_x, origin_y;
    /* Map pixel under the picture's first column and row. */
    int map_x, map_y;
    /* Word addresses of the layers' characters in the frame's VRAM. */
    uint16_t lower_chars, upper_chars;
    uint16_t cgram[LUFIA2_HD2D_PLANE_COLOURS];
    /* A flash the game lays over the map but not over the figures: what is
     * left of the map's colours, and what comes on top (red, green, blue),
     * 1 full white, or off where it is negative; {1, 0, 0, 0} for none. `cgram` is without it where the
     * map is shown in 3D. */
    float flash[4];
    uint8_t map_id;
    /* The map is made of rooms, of which the game shows one at a time: a
     * house's inside, a cave. Beyond a room's walls there is nothing. */
    bool rooms;
    /* Where the party leader is, in map pixels: the game's own position,
     * 16 to a cell (the top left of the cell it is walking in). */
    int party_x, party_y;
    /* On a map of rooms, the whole map, a byte a cell row by row: not zero
     * where the cell belongs to a room the game does not show. NULL on
     * other maps. A town built in 3D shows only what is not hidden. */
    const uint8_t *hidden;
    unsigned cells_wide, cells_high;
    /* While a lever lets the water of a map built in 3D out or in, the game
     * lays it on the upper layer and scrolls that on its own. The upper
     * layer's words, over the window, of the water when it is full, level
     * with the floor; NULL while it stands still. `water_low`: how many
     * pixels lower than that it is now. */
    const uint16_t *water;
    int water_low;
    /* Under the sea the upper layer is the water itself, mixed half and half
     * into everything else, the sprites too: its words over the window. NULL
     * on other maps. `upper` is then empty. `sprites_dry`: all but the
     * sprites, which the game draws over the water (map CC). `open_water`:
     * the water is a surface, and what stands above it stays dry (map CD). */
    const uint16_t *veil;
    float veil_share;   /* how much of the mix it is: a half, or all */
    bool sprites_dry;
    bool open_water;
    /* On a mountain the lower layer is no ground but the land far off, which
     * goes by at a quarter of the map's pace: its words over the picture,
     * LUFIA2_HD2D_FAR_WIDE by LUFIA2_HD2D_FAR_HIGH tiles, and the pixel of
     * them (parts too) under the picture's first column and row. NULL on
     * other maps. `lower` is then empty where the map itself has nothing. */
    const uint16_t *far;
    float far_x, far_y;
    /* Outside a tower the land far off is the third layer, whole behind the
     * map, and the picture of it is taken as it is. One byte for a pixel of
     * the picture: its lowest bit where the tile of that layer lies over the
     * map all the same (a window, text), above that the layer's colour there,
     * also where the game's picture leaves it out. NULL on other maps. */
    const uint8_t *far_third;
} Lufia2Hd2dField;

/* One OAM entry, decoded. Battle and the world map take the pixels from the
 * OBJ layer; a field draws them from `tile`. */
typedef struct Lufia2Hd2dSprite {
    /* SNES screen coordinates of the top-left. On a field they are where
     * the sprite really is, past any edge of the screen: OAM wraps, and the
     * game's own record of who stands where says which turn it is on. */
    int16_t x, y;
    uint8_t width, height;
    uint8_t priority;        /* 0..3 */
    uint8_t palette;         /* 0..7 */
    uint8_t slot;
    uint8_t flip;            /* 1 mirrored left to right, 2 top to bottom */
    uint16_t tile;           /* character, with the table in bit 8 */
} Lufia2Hd2dSprite;

/* Composition state of one scanline. */
typedef struct Lufia2Hd2dLine {
    uint8_t main_enable;     /* TM */
    uint8_t sub_enable;      /* TS */
    uint8_t cgwsel;
    uint8_t cgadsub;
} Lufia2Hd2dLine;

/* An enemy slot's picture rectangle, from the battle's own records. */
typedef struct Lufia2Hd2dEnemy {
    int16_t x, y;
    uint16_t width, height;
} Lufia2Hd2dEnemy;

typedef struct Lufia2Hd2dFrame {
    Lufia2Hd2dKind kind;
    /* ARGB8888, alpha 0 or 255, master brightness already applied. `width`
     * columns per row; SNES x = 0 is column `native_x`. */
    const uint32_t *layer[LUFIA2_HD2D_LAYERS];
    /* The authentic composite of the same frame, same geometry. */
    const uint32_t *flat;
    unsigned width, height;
    unsigned native_x;

    uint32_t serial;         /* guest frame this picture belongs to */
    uint8_t background_id;
    uint8_t brightness;      /* 0..15 */
    /* The game bends the picture on its way into a battle: per line how many
     * pixels further right its picture comes from. */
    bool waved;
    int16_t wave[LUFIA2_HD2D_HEIGHT];
    uint32_t backdrop;       /* ARGB of CGRAM entry 0 at this brightness */

    Lufia2Hd2dLine lines[LUFIA2_HD2D_HEIGHT];

    /* Enemies are OBJ while commands are chosen and BG2 tiles while actions
     * play out; the interface owns whichever of the two they are not on. */
    bool enemies_on_bg2;
    /* The battle has come up but none of its panels has: the party stands
     * where its status cards are about to be drawn. */
    bool battle_opening;
    Lufia2Hd2dEnemy enemies[LUFIA2_HD2D_ENEMIES];
    unsigned enemy_count;

    Lufia2Hd2dSprite sprites[LUFIA2_HD2D_OAM_SLOTS];
    unsigned sprite_count;
    /* A field's only: true where a sprite belongs to no character (a
     * monster, a thing, a loose shadow, or no actor at all), so that the
     * foot shadow drawn into it stays. Not recorded: false in a loaded
     * frame. */
    bool sprite_keeps_shadow[LUFIA2_HD2D_OAM_SLOTS];
    /* A field's only: the actor a sprite belongs to, as its slot + 1; 0
     * where that is not known (no actor's, or not a field). Not recorded:
     * 0 in a loaded frame. */
    uint8_t sprite_owner[LUFIA2_HD2D_OAM_SLOTS];
    /* With an owner: the picture row its feet end on (bottom of the tile
     * its place is), where what it carries or holds over its head belongs. */
    int16_t sprite_owner_feet[LUFIA2_HD2D_OAM_SLOTS];
    /* Whether the game's actor in each slot is in a jump: over a ledge, a
     * gap, down into a pit. */
    bool actor_jumps[LUFIA2_HD2D_JUMP_SLOTS];
    /* What the sprites are drawn from: all of VRAM, where in it the two
     * sprite character tables lie, and the sprites' half of the palette as
     * the game wrote it. A field's sprites are drawn from these by the
     * scene builder, not taken from the PPU's picture, which ends where its
     * screen does. */
    const uint16_t *vram;        /* LUFIA2_HD2D_VRAM_WORDS */
    uint16_t sprite_chars[2];
    uint16_t sprite_cgram[128];

    /* World map only. */
    Lufia2Hd2dPlane plane;
    /* Towns and dungeons only. */
    Lufia2Hd2dField field;
} Lufia2Hd2dFrame;

typedef enum Lufia2Hd2dActorKind {
    LUFIA2_HD2D_ACTOR_ENEMY = 0,
    /* A party member out on the floor. One shown inside its status card,
     * as while commands are chosen, belongs to the interface instead. */
    LUFIA2_HD2D_ACTOR_HERO,
    /* Cursor, damage digits, effect sprites: no footing of their own. */
    LUFIA2_HD2D_ACTOR_FLOATER,
} Lufia2Hd2dActorKind;

/* A billboard: a tight rectangle of the actor picture and the screen row
 * where it meets the floor. */
typedef struct Lufia2Hd2dActor {
    Lufia2Hd2dActorKind kind;
    int16_t x0, y0, x1, y1;  /* picture columns/rows, exclusive end */
    int16_t foot;            /* floor contact row, picture coordinates */
    /* Where in the actor picture its pixels are, as an offset from where
     * it stands: zero, but for an actor of a town built in 3D that overlaps
     * another, which is drawn again on its own, whole, in a strip below. */
    int16_t picture_dx, picture_dy;
    /* On a field: the game's actor it is or belongs to (slot + 1, 0 when
     * unknown), and whether it is loose entries only, no body: something
     * thrown, shot or carried, or a small creature. */
    uint8_t owner;
    bool loose;
    bool jumps;                  /* in the air: a jump over or off a ledge */
    int16_t place;               /* with an owner: the row its place ends on */
    uint8_t pillar;              /* a pillar one pushes, given its depth: 1
                                    with a round shaft, 2 square all over, 3
                                    a statue, 4 the head alone of one whose
                                    foot another covers */
    bool lies;                   /* a slab in the floor, pushed along it */
    uint8_t chest;               /* on such a slab a chest, 16 by 16: which
                                    corner of it, 1 + (east) + 2 * (south) */
    bool falls;                  /* a floor that gives way, or who is on it:
                                    `fallen` pixels down by now */
    int16_t fallen;
    bool low;                    /* where there is a bridge: under it, or it
                                    is not there */
    bool over;                   /* the tools' icons round the party: over
                                    all that stands, wherever they fly */
} Lufia2Hd2dActor;

/* One tile of one layer of a field that stands: part of an object drawn for
 * the map (lufia2_hd2d_objects.h). */
typedef struct Lufia2Hd2dCard {
    uint16_t tx, ty;             /* tile of the window */
    /* Window pixel row of its foot line, where its object meets the ground:
     * the tile stands in the upright plane through that row, as high above
     * the ground as it is drawn above the line. */
    uint16_t foot;
    /* Tile rows of wall its object has, 255 when all of it stands. What is
     * drawn above the wall is roof (lufia2_hd2d_objects.h): level at the
     * wall's height, which is `cap` pixels at the tile's left and at its
     * right edge, and rising to the north once the picture is `flat` tile
     * rows past the eaves. */
    uint8_t eave;
    uint8_t flat;
    uint16_t cap[2];
    uint8_t upper;               /* the upper layer's tile, else the lower's */
    uint8_t high;                /* the game draws it over its sprites */
    /* Tile rows below the ground of the floor it is on, zero for the ground
     * itself; `lies` when it is that floor's picture and does not stand. */
    uint8_t sunk;
    uint8_t lies;
    /* What stands on another object: tile rows from its foot line down to
     * that object's, zero when it stands on none, and the eave, flat and
     * cap of that object where it stands. Its foot line then lies on that
     * object's surface and not on the ground. */
    uint8_t on_rise;
    uint8_t on_eave, on_flat;
    uint16_t on_cap[2];
    /* Where the thing ends beside this tile, LUFIA2_HD2D_EDGE_ bits: the
     * sides of the pit over a floor that lies lower, and of what stands on
     * a roof, were never drawn and are filled in there. Of a pit the west
     * and the east bit are where the ground closes beside this tile, be it
     * the floor's picture or that of what stands down on it. */
    uint8_t edges;
    /* For a tile of such a pit: the wall the map does draw of it, the one
     * at its north end. `face_rows` tile rows of it stand in this tile's
     * column, the lowest of them just north of window tile row `face_ty`,
     * on the upper layer if `face_upper`. The walls at the side are made of
     * it. Zero rows when none is drawn there. */
    uint16_t face_ty;
    uint8_t face_rows;
    uint8_t face_upper;
} Lufia2Hd2dCard;

enum {
    LUFIA2_HD2D_EDGE_WEST = 1,
    LUFIA2_HD2D_EDGE_EAST = 2,
    LUFIA2_HD2D_EDGE_NORTH = 4,
    LUFIA2_HD2D_EDGE_SOUTH = 8
};

/* A wall of something that stands, seen from its side. The maps picture
 * everything from the front, so where a building ends, or where part of it
 * stands further south than the part beside it, there is no picture of the
 * wall that faces sideways, and a camera that stands nearer than the game's
 * would look past the front at the ground behind it. Such a wall is made of
 * the last column of the picture it joins, in the shade. */
typedef struct Lufia2Hd2dSide {
    uint16_t tx, ty;             /* the tile whose edge it carries on from */
    uint16_t foot;               /* window pixel row of that tile's foot line */
    /* Window pixel row of the foot line it runs north to: every point of
     * the tile's edge is joined to the point that far north of it. */
    int16_t back;
    uint8_t eave, flat;          /* as the tile's card has them */
    uint16_t cap;                /* the wall's height at this edge, pixels */
    uint8_t right;               /* at the tile's right edge, else its left */
    uint8_t upper;               /* the upper layer's tile, else the lower's */
    /* Not zero on the top row of a wall where the object ends: the tile
     * rows of roof above it. The wall then carries a gable, the triangle
     * between the eaves and the ridge of that roof. */
    uint8_t gable;
} Lufia2Hd2dSide;

/* The field window made ready to draw. */
/* A tile of a map built in 3D that shows otherwise than the scene was built:
 * a door that opened, a chest. Its two layers as the PPU draws them now,
 * RGBA8888, alpha zero where the colour is 0. */
typedef struct Lufia2Hd2dTilePatch {
    int tile_x, tile_y;          /* map tile */
    uint16_t lower_word, upper_word;
    /* One of its characters, or a colour it draws with, changed since the
     * scene's pictures were last drawn anew: the game animates it (fire,
     * water, lava) and its words say nothing of that. */
    bool animated;
    /* Its upper layer is drawn standing (a pillar pushed here). */
    bool stands;
    uint8_t lower[8 * 8 * 4], upper[8 * 8 * 4];
    /* Bit x of byte y: the upper layer as the scene was built shows nothing
     * there (bare floor), so what the game draws there later goes on the
     * ground. */
    uint8_t bare[8];
} Lufia2Hd2dTilePatch;

/* A door or a chest is a few tiles, a wall that opens a hundred; so are the
 * first frames of a map, while the PPU still holds the one before. More
 * than LUFIA2_HD2D_FEW_PATCHES changed tiles in the window are drawn anew
 * once they last more than a picture, more than LUFIA2_HD2D_TILE_PATCHES
 * never.
 * Of the tiles that show as built but are animated, a few braziers are a
 * dozen, a canal a few hundred; more than LUFIA2_HD2D_MOVED_PATCHES at once
 * is a palette fading or the characters of another map, and none of them
 * is drawn anew -- unless no more than LUFIA2_HD2D_CYCLED_ROWS palette rows
 * changed: a fade turns every row, a lake of lava (Ruby Cave B3, 1500 tiles
 * of the window) only its own. */
enum {
    LUFIA2_HD2D_FEW_PATCHES = 64,
    LUFIA2_HD2D_TILE_PATCHES = 1024,
    LUFIA2_HD2D_MOVED_PATCHES = 512,
    LUFIA2_HD2D_CYCLED_PATCHES = 4096,
    LUFIA2_HD2D_CYCLED_ROWS = 2,
    /* Besides these: the tiles of a channel the party fills with water. */
    LUFIA2_HD2D_FLOOD_PATCHES = 1024
};

typedef struct Lufia2Hd2dGround {
    /* Premultiplied RGBA8888 at full brightness, `tiles_wide * 8` by
     * `tiles_high * 8`: the lower layer is opaque throughout, the upper one
     * where it has picture. */
    const uint8_t *lower, *upper;
    /* Four bytes a pixel of the window. First and second: how many rows of
     * picture the thing the upper and the lower layer draws there is above
     * the ground; a step back on the ground and a step up are both one row
     * of this picture, so that is also how far south of where it is drawn
     * it stands. Third: 255 where what shows is drawn over the sprites.
     * Fourth: 255 where the upper layer has picture. */
    const uint8_t *relief;
    unsigned tiles_wide, tiles_high;
    int origin_x, origin_y;      /* as in the field */
    int map_x, map_y;
    uint8_t map_id;
    uint8_t backdrop[3];         /* what shows where there is no map */
    float flash[4];              /* the field's: never 0 in the first */
    unsigned tallest;            /* greatest height in the relief, in rows */
    /* A room or a cave: beyond its walls there is nothing. */
    bool enclosed;
    int party_x, party_y;        /* as in the field */
    /* As the field has them: the cells of the rooms not shown. */
    const uint8_t *hidden;
    unsigned cells_wide, cells_high;
    /* A map whose objects have been drawn is staged as a ground with those
     * objects standing on it, and `cards` is not NULL: every tile that
     * stands, north to south, and every tile of a floor that lies lower.
     * `soil` is then the ground alone, both layers in one picture with what
     * stands taken out of it and the gap closed with the ground beside it.
     * Its fourth byte is zero where the ground is open over such a floor,
     * and one looks down through it at the cards below. The relief holds
     * the objects' heights above the ground, and its third byte only what
     * lies flat and is drawn over the sprites. */
    const uint8_t *soil;
    const Lufia2Hd2dCard *cards;
    unsigned card_count;
    /* The walls that face sideways, in no order. */
    const Lufia2Hd2dSide *sides;
    unsigned side_count;
    /* On a map built in 3D: `patches_known` when this window's tiles were
     * compared with the scene's, and then every tile of the window, not
     * hidden, that the map shows otherwise. Not known (a window the scene
     * has no tiles for, or too many changed: a map being loaded) leaves
     * the scene as it is. */
    bool patches_known;
    const Lufia2Hd2dTilePatch *patches;
    unsigned patch_count;
    /* With them, every tile of the window, not hidden, that shows as built
     * but which the game has animated since the last scene: drawn anew
     * from what the PPU holds now, since the words stay as they were. */
    const Lufia2Hd2dTilePatch *moved;
    unsigned moved_count;
    /* Water on its way up or down (Lufia2Hd2dField's `water`): its picture
     * over the window, as `upper`, and how far below the floor it is. NULL
     * while it stands still. */
    const uint8_t *water;
    int water_low;
    /* The water everything is seen through (Lufia2Hd2dField's `veil`): its
     * picture over the window, as `upper`, or NULL; whether the sprites
     * stay out of it, and whether all that is above it does. */
    const uint8_t *veil;
    float veil_share;   /* how much of the mix it is: a half, or all */
    bool sprites_dry;
    bool open_water;
    /* The land far off, 8 pixels a tile, opaque (Lufia2Hd2dField's `far`),
     * or NULL. */
    const uint8_t *far;
    float far_x, far_y;
    bool far_third;     /* it is the third layer's: outside a tower */
} Lufia2Hd2dGround;

typedef struct Lufia2Hd2dScene {
    Lufia2Hd2dKind kind;
    /* Premultiplied RGBA8888 in memory order R,G,B,A; `width` x `height`. */
    const uint8_t *background;   /* BG1; unused on the world map */
    /* World sprites: OBJ and BG2 enemies. This picture has a size of its
     * own, `actors_width` x `actors_height`, and its first pixel lies at
     * picture column `actors_x`, row `actors_y`: on a field it reaches past
     * the frame, above it most of all. */
    const uint8_t *actors;
    int actors_x, actors_y;
    unsigned actors_width, actors_height;
    /* What the authentic frame shows beyond the world picture: panels, text,
     * icons, flashes, and the party portraits in their status cards.
     * out = interface.rgb + (1 - interface.a) * scene. */
    const uint8_t *interface;
    unsigned width, height;
    unsigned native_x;

    /* Opaque BG1 column range; the PPU windows a few edge columns away. */
    unsigned background_x0, background_x1;
    /* Share of that range's pixels BG1 actually covers. A transition that
     * windows the background away lowers it. */
    float background_cover;

    Lufia2Hd2dActor actor[LUFIA2_HD2D_MAX_ACTORS];
    unsigned actor_count;

    uint8_t background_id;
    float brightness;            /* 0..1 */
    const int16_t *wave;         /* per line, NULL: straight (frame) */
    uint32_t serial;

    /* World map only; borrowed from the frame. */
    Lufia2Hd2dPlane plane;
    /* Towns and dungeons only. */
    Lufia2Hd2dGround ground;
} Lufia2Hd2dScene;

/* ---- capture -------------------------------------------------------- */

struct Ppu;
struct Lufia2BattleState;

/* The user's switch for each kind, and whether the active presenter can draw
 * a scene at all. Capture runs only while both hold. */
void Lufia2Hd2dSetEnabled(Lufia2Hd2dKind kind, bool enabled);
void Lufia2Hd2dSetAvailable(bool available);
bool Lufia2Hd2dEnabled(Lufia2Hd2dKind kind);

/* The game leaves out of OAM whoever stands outside its 256-pixel screen. A
 * staged field shows more than that. HD-2D never changes the game: the hook
 * only reads the window the sprite routine has just written, and runs that
 * routine again over a copy of WRAM for a window as large as the view, to
 * draw the actors past the game's window itself (their frames go into the
 * staged copy of VRAM alone). Met only where the game runs that routine's
 * own instructions, as the exact-timing build does. Call once at start-up,
 * after the program is chosen. */
void Lufia2Hd2dInstallHooks(void);

/* Always false now: the host's widescreen rebuild of the sprite list runs
 * as it does in 2D. Kept for that pass's call. */
bool Lufia2Hd2dWidensFieldSprites(void);
/* The game's sprite routine, on direct page `page`, has its list of field
 * sprites ready in WRAM, widened or not. Only reads. */
void Lufia2Hd2dSpritesListed(unsigned page);

/* What the host's own layout decision says is on screen. */
typedef enum Lufia2Hd2dShown {
    LUFIA2_HD2D_SHOWN_OTHER = 0,
    LUFIA2_HD2D_SHOWN_WORLD_MAP,
    LUFIA2_HD2D_SHOWN_FIELD,
} Lufia2Hd2dShown;

/* Bracket the PPU scanout of one guest frame. Begin arms the captures when
 * a staged scene is visible -- Battle from its own state, the world map and
 * the field when the host says their layout is up -- and returns whether it
 * did; `render_flags` gains the new-renderer bit the extraction needs. End
 * publishes the layers together with `flat`, the frame the PPU just drew. */
bool Lufia2Hd2dBeginFrame(struct Ppu *ppu,
                         const struct Lufia2BattleState *battle,
                         Lufia2Hd2dShown shown, unsigned frame_width,
                         unsigned extra, int *render_flags);
void Lufia2Hd2dEndFrame(struct Ppu *ppu, const uint8_t *wram,
                       const uint8_t *flat, uint32_t serial);

/* The most recent staged frame, or NULL when the last frame was not one. */
const Lufia2Hd2dFrame *Lufia2Hd2dCurrent(void);

/* ---- scene ---------------------------------------------------------- */

/* Splits a frame into world and interface. The scene borrows storage owned
 * by the builder; it stays valid until the next call. */
void Lufia2Hd2dBuildScene(const Lufia2Hd2dFrame *frame,
                         Lufia2Hd2dScene *scene);

/* ---- recording ------------------------------------------------------ */

/* A self-contained frame for offline replay (scripts/tests/hd2d_preview.c).
 * Load returns a frame that owns its planes; free it with Free. */
bool Lufia2Hd2dSaveFrame(const char *path, const Lufia2Hd2dFrame *frame);
bool Lufia2Hd2dLoadFrame(const char *path, Lufia2Hd2dFrame *frame);
void Lufia2Hd2dFreeFrame(Lufia2Hd2dFrame *frame);

#endif
