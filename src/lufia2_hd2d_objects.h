#ifndef LUFIA2_HD2D_OBJECTS_H
#define LUFIA2_HD2D_OBJECTS_H

#include <stdbool.h>
#include <stdint.h>

/* What stands on a town's or a dungeon's map.
 *
 * The game's maps do not say which tiles together picture one thing, and
 * guessing it from layering and collision came out right for one house and
 * wrong for the next. So it is drawn by hand, in tools/hd2d_editor, and kept
 * as one small text file per map, `map_XX.txt`:
 *
 *   lufia2-hd2d-objects 1
 *   map 03 48 50                 map number (hex), size in 16-pixel cells
 *   object house Inn             kind, then a name for people
 *   row 40 28-39 b 44 u          tile row, runs of columns, layers: l lower,
 *                                u upper, b both; tiles are 8 pixels
 *   foot 47 28-39                optional: the tiles it stands on
 *   eave 6                       optional: its walls are six tiles high
 *   eave 9 30-33                 optional: nine in these columns, a gable
 *   sink 4                       optional: it lies four tiles below the
 *                                ground: water, the bottom of a pit
 *
 * Every tile of an object stands on a base row, and the bottom edge of that
 * row is its foot line, where its picture meets the ground:
 *
 *   1. the nearest tile marked `foot` at or below it in its column;
 *   2. else the nearest such tile in the nearest column that has one, the
 *      left one when two are as near: a beam hangs where its posts stand;
 *   3. else the lowest tile of the object in its column.
 *
 * An object with no `foot` line stands on its lowest tile in each column.
 *
 * What is drawn above the foot line stands upright, a row of picture for a
 * row of height. A building is not a wall as tall as its picture: above the
 * eaves the picture shows its roof, which goes back as much as up. `eave`
 * says how many tile rows of wall there are; what is drawn above them is
 * roof. The roof is one surface over the whole object, so that a house with
 * a wing stays whole: level at the eaves as far north as the object's last
 * foot line, and from there rising to the ridge.
 *
 * A wall can be higher in some columns than in others: the triangle under a
 * roof whose ridge runs north, a tower. `eave` followed by columns gives
 * those columns their own height; the roof then lies level at that height
 * in each column, a ridge running north, until the slope behind it is
 * higher. Between two columns the height runs evenly from one to the other.
 *
 * Not everything stands on the ground. An object with `sink` does not stand
 * at all: it is a floor that lies that many tile rows lower, the water of a
 * canal, and the ground is open above it. What stands with its foot line on
 * such a floor, at least half of it, stands down there: a quay wall whose
 * face the map draws from the street down to the water, the face of a bridge
 * under its rail. The walls at the west and the east of the hole, which the
 * map shows edge on, are made of the one it draws at the north.
 *
 * An object of the kind `dormer` stands on the object drawn under its foot
 * line, where that object's surface is: a dormer upright on a roof, a
 * chimney, a post on a wall. Its own `eave` gives it a roof above that many
 * rows of front.
 *
 * The files are looked for in the directory LUFIA2_HD2D_OBJECTS names, else
 * in assets/hd2d beside the executable, and are read again when they change,
 * so a map can be drawn while the game shows it. */

enum { LUFIA2_HD2D_NO_EAVE = 255, LUFIA2_HD2D_MAX_SINK = 31 };

typedef struct Lufia2Hd2dStand {
    /* Object the lower and the upper layer's tile belongs to, counted from
     * one; zero where the layer lies flat. */
    uint16_t object[2];
    /* Tile rows from the tile's bottom edge down to the foot line. */
    uint8_t rise[2];
    /* Tile rows of wall its object has, LUFIA2_HD2D_NO_EAVE for all. */
    uint8_t eave[2];
    /* Tile rows of wall in this column, the same unless it was given its
     * own; and the height of the wall in pixels at the tile's left and at
     * its right edge. */
    uint8_t wall[2];
    uint16_t cap[2][2];
    /* Tile rows its foot line lies south of the northernmost one that has
     * roof above it: that far its roof lies level before it rises. */
    uint8_t flat[2];
    /* Tile rows below the ground of the floor it is on, zero for the ground
     * itself; and whether it is that floor's own picture, lying on it, and
     * not something that stands there. */
    uint8_t sunk[2];
    uint8_t lies[2];
    /* What a dormer stands on: tile rows from its foot line down to the
     * foot line of the object under it, zero when it stands on none, and
     * the eave, flat and cap of that object's tile there. */
    uint8_t on_rise[2];
    uint8_t on_eave[2], on_flat[2];
    uint16_t on_cap[2][2];
} Lufia2Hd2dStand;

typedef struct Lufia2Hd2dObjects {
    unsigned tiles_wide, tiles_high;     /* the map, in 8-pixel tiles */
    unsigned object_count;
    const Lufia2Hd2dStand *tiles;        /* row-major */
} Lufia2Hd2dObjects;

/* Where the files are when LUFIA2_HD2D_OBJECTS does not say; `assets/hd2d`
 * under the working directory until this is called. */
void Lufia2Hd2dObjectsSetDirectory(const char *directory);
const char *Lufia2Hd2dObjectsDirectory(void);

/* The objects drawn for a map, or NULL when it has none. The answer stays
 * valid until the next call. */
const Lufia2Hd2dObjects *Lufia2Hd2dObjectsFor(uint8_t map_id);

/* Reads one file; for the tools. False when it holds no object. */
bool Lufia2Hd2dObjectsLoad(const char *path, Lufia2Hd2dObjects *objects);
void Lufia2Hd2dObjectsFree(Lufia2Hd2dObjects *objects);

#endif
