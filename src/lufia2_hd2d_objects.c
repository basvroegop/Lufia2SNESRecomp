#include "lufia2_hd2d_objects.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

enum {
    MAPS = 256,
    LINE_BYTES = 4096,
    /* Frames between two looks at a file's date. */
    CHECK_EVERY = 30,
    LAYER_LOWER = 1,
    LAYER_UPPER = 2,
    MEMBER = 1,
    FOOT = 2,
};

/* One tile of the object being read. */
typedef struct Mark {
    uint16_t x, y;
    uint8_t layers;
    bool foot;
} Mark;

typedef struct Reader {
    Lufia2Hd2dStand *tiles;
    unsigned wide, high;
    unsigned objects;
    Mark *marks;
    size_t mark_count, mark_room;
    bool open;                   /* between an `object` line and the next */
    uint8_t eave;                /* of the object being read */
    uint8_t *column_eave;        /* per map column, zero where not given */
    uint8_t sink;                /* tile rows it lies below the ground */
    bool perch;                  /* it stands on the object under it */
    uint8_t *perches;            /* per object, counted from one */
    size_t perch_room;
} Reader;

static char s_directory[1024] = "assets/hd2d";

void Lufia2Hd2dObjectsSetDirectory(const char *directory) {
    if (directory && *directory)
        snprintf(s_directory, sizeof s_directory, "%s", directory);
}

const char *Lufia2Hd2dObjectsDirectory(void) {
    return s_directory;
}

static Mark *FindMark(Reader *reader, unsigned x, unsigned y) {
    for (size_t i = 0; i < reader->mark_count; i++)
        if (reader->marks[i].x == x && reader->marks[i].y == y)
            return &reader->marks[i];
    return NULL;
}

static Mark *AddMark(Reader *reader, unsigned x, unsigned y) {
    Mark *mark = FindMark(reader, x, y);
    if (mark)
        return mark;
    if (reader->mark_count == reader->mark_room) {
        const size_t room = reader->mark_room ? reader->mark_room * 2 : 256;
        Mark *grown = (Mark *)realloc(reader->marks, room * sizeof *grown);
        if (!grown)
            return NULL;
        reader->marks = grown;
        reader->mark_room = room;
    }
    mark = &reader->marks[reader->mark_count++];
    mark->x = (uint16_t)x;
    mark->y = (uint16_t)y;
    mark->layers = 0;
    mark->foot = false;
    return mark;
}

/* The object that was being read is complete: every tile of it is given its
 * base row and written to the map. */
static void CloseObject(Reader *reader) {
    if (!reader->open)
        return;
    reader->open = false;
    if (!reader->mark_count || !reader->tiles ||
        reader->objects == UINT16_MAX)
        return;

    unsigned x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0;
    for (size_t i = 0; i < reader->mark_count; i++) {
        const Mark *mark = &reader->marks[i];
        if (mark->x < x0) x0 = mark->x;
        if (mark->y < y0) y0 = mark->y;
        if (mark->x > x1) x1 = mark->x;
        if (mark->y > y1) y1 = mark->y;
    }
    const unsigned wide = x1 - x0 + 1, high = y1 - y0 + 1;
    uint8_t *grid = (uint8_t *)calloc((size_t)wide * high, 1);
    if (!grid)
        return;
    for (size_t i = 0; i < reader->mark_count; i++) {
        const Mark *mark = &reader->marks[i];
        /* A foot counts only on a tile of the object. */
        if (mark->layers)
            grid[(size_t)(mark->y - y0) * wide + (mark->x - x0)] =
                (uint8_t)(MEMBER | (mark->foot ? FOOT : 0));
    }

    /* Which columns the object has, and where the northernmost foot line
     * under its roof is, come out of a first pass over its tiles. A part
     * with no roof, a shed against a house, does not count: the roof starts
     * to rise where the part that carries it stands. */
    uint8_t *column = (uint8_t *)calloc(wide, 1);
    uint16_t *rises =
        (uint16_t *)calloc(reader->mark_count, sizeof *rises);
    if (!column || !rises) {
        free(column);
        free(rises);
        free(grid);
        return;
    }
    unsigned north_foot = UINT32_MAX;
    for (size_t i = 0; i < reader->mark_count; i++) {
        const Mark *mark = &reader->marks[i];
        if (!mark->layers)
            continue;
        const unsigned x = mark->x - x0, y = mark->y - y0;
        column[x] = 1;
        int base = -1;
        /* Its own column first, then the columns beside it, nearest first
         * and the left one before the right. */
        for (unsigned apart = 0; apart < wide && base < 0; apart++)
            for (int side = 0; side < (apart ? 2 : 1) && base < 0; side++) {
                const int column = side ? (int)(x + apart)
                                        : (int)x - (int)apart;
                if (column < 0 || column >= (int)wide)
                    continue;
                for (unsigned row = y; row < high; row++)
                    if (grid[(size_t)row * wide + (unsigned)column] & FOOT) {
                        base = (int)row;
                        break;
                    }
            }
        if (base < 0)
            for (unsigned row = high; row-- > y;)
                if (grid[(size_t)row * wide + x] & MEMBER) {
                    base = (int)row;
                    break;
                }
        rises[i] = (uint16_t)((unsigned)base - y);
        if (rises[i] >= reader->eave &&
            y0 + (unsigned)base + 1u < north_foot)
            north_foot = y0 + (unsigned)base + 1u;
    }

    const uint16_t id = (uint16_t)++reader->objects;
    if (id >= reader->perch_room) {
        const size_t room = reader->perch_room ? reader->perch_room * 2 : 64;
        uint8_t *grown = (uint8_t *)realloc(reader->perches, room);
        if (grown) {
            memset(grown + reader->perch_room, 0, room - reader->perch_room);
            reader->perches = grown;
            reader->perch_room = room;
        }
    }
    if (id < reader->perch_room)
        reader->perches[id] = reader->perch && !reader->sink;
    /* A floor that lies lower has no foot and no roof: all of it lies. */
    const unsigned eave = reader->sink ? LUFIA2_HD2D_NO_EAVE : reader->eave;
    for (size_t i = 0; i < reader->mark_count; i++) {
        const Mark *mark = &reader->marks[i];
        if (!mark->layers)
            continue;
        const unsigned x = mark->x - x0, rise = reader->sink ? 0u : rises[i];
        const unsigned foot_row = mark->y + rise + 1u;
        const unsigned flat = foot_row > north_foot ? foot_row - north_foot
                                                    : 0u;
        /* The wall's height here and in the columns beside it. */
        unsigned rows[3];
        for (int k = 0; k < 3; k++) {
            const int at = (int)x + k - 1;
            const bool there = at >= 0 && at < (int)wide && column[at];
            const unsigned given =
                there && reader->column_eave
                    ? reader->column_eave[x0 + (unsigned)at] : 0u;
            rows[k] = !there ? UINT32_MAX : given ? given : eave;
        }
        if (rows[0] == UINT32_MAX) rows[0] = rows[1];
        if (rows[2] == UINT32_MAX) rows[2] = rows[1];
        Lufia2Hd2dStand *stand =
            &reader->tiles[(size_t)mark->y * reader->wide + mark->x];
        for (int layer = 0; layer < 2; layer++)
            if (mark->layers & (layer ? LAYER_UPPER : LAYER_LOWER)) {
                memset(stand->on_cap[layer], 0, sizeof stand->on_cap[layer]);
                stand->on_rise[layer] = 0;
                stand->on_eave[layer] = LUFIA2_HD2D_NO_EAVE;
                stand->on_flat[layer] = 0;
                stand->sunk[layer] = reader->sink;
                stand->lies[layer] = reader->sink != 0;
                stand->object[layer] = id;
                stand->rise[layer] = (uint8_t)(rise > 255u ? 255u : rise);
                stand->eave[layer] = (uint8_t)eave;
                stand->flat[layer] = (uint8_t)(flat > 255u ? 255u : flat);
                if (eave == LUFIA2_HD2D_NO_EAVE) {
                    stand->wall[layer] = LUFIA2_HD2D_NO_EAVE;
                    stand->cap[layer][0] = stand->cap[layer][1] = UINT16_MAX;
                } else {
                    stand->wall[layer] = (uint8_t)rows[1];
                    stand->cap[layer][0] =
                        (uint16_t)((rows[0] + rows[1]) * 4u);
                    stand->cap[layer][1] =
                        (uint16_t)((rows[1] + rows[2]) * 4u);
                }
            }
    }
    free(column);
    free(rises);
    free(grid);
}

/* What the objects stand on, once all of them are on the map.
 *
 * A floor that lies lower carries what stands on it. Every stretch of an
 * object that shares a foot line is asked what lies just south of that line,
 * tile by tile; where at least half of it is such a floor the whole stretch
 * stands down there, so that a wall along a canal does not break at an end
 * post that stands on the quay. A tree at the far bank is not carried down:
 * what lies under its own picture does not count, only what its foot line
 * borders on.
 *
 * A dormer stands on the object drawn just under its foot line in its own
 * column, else in the nearest column of the same stretch that has one. */
typedef struct Stretch {
    uint32_t key;                /* object and foot row, zero when free */
    uint16_t tiles, wet;
    uint8_t deep;
} Stretch;

static Stretch *StretchFor(Stretch *table, size_t room, uint16_t object,
                           unsigned row, bool make) {
    const uint32_t key = ((uint32_t)object << 12) ^ (row + 1u);
    size_t at = (size_t)(key * 2654435761u) & (room - 1u);
    for (size_t tries = 0; tries < room; tries++) {
        if (table[at].key == key)
            return &table[at];
        if (!table[at].key) {
            if (!make)
                return NULL;
            table[at].key = key;
            return &table[at];
        }
        at = (at + 1u) & (room - 1u);
    }
    return NULL;
}

static void Settle(Reader *reader) {
    const unsigned wide = reader->wide, high = reader->high;
    Lufia2Hd2dStand *tiles = reader->tiles;
    size_t feet = 0;
    for (size_t i = 0; i < (size_t)wide * high; i++)
        for (int layer = 0; layer < 2; layer++)
            feet += tiles[i].object[layer] && !tiles[i].lies[layer] &&
                    !tiles[i].rise[layer];
    size_t room = 64;
    while (room < feet * 2u)
        room *= 2u;
    Stretch *table = (Stretch *)calloc(room, sizeof *table);
    if (!table)
        return;

    for (unsigned y = 0; y < high; y++)
        for (unsigned x = 0; x < wide; x++) {
            const Lufia2Hd2dStand *stand = &tiles[(size_t)y * wide + x];
            for (int layer = 0; layer < 2; layer++) {
                if (!stand->object[layer] || stand->lies[layer] ||
                    stand->rise[layer])
                    continue;
                Stretch *stretch = StretchFor(table, room,
                                              stand->object[layer], y, true);
                if (!stretch)
                    continue;
                unsigned deep = 0;
                if (y + 1u < high) {
                    const Lufia2Hd2dStand *under =
                        &tiles[(size_t)(y + 1u) * wide + x];
                    for (int other = 0; other < 2; other++)
                        if (under->lies[other] && under->sunk[other] > deep)
                            deep = under->sunk[other];
                }
                if (stretch->tiles < UINT16_MAX)
                    stretch->tiles++;
                if (deep && stretch->wet < UINT16_MAX)
                    stretch->wet++;
                if (deep > stretch->deep)
                    stretch->deep = (uint8_t)deep;
            }
        }
    for (unsigned y = 0; y < high; y++)
        for (unsigned x = 0; x < wide; x++) {
            Lufia2Hd2dStand *stand = &tiles[(size_t)y * wide + x];
            for (int layer = 0; layer < 2; layer++) {
                if (!stand->object[layer] || stand->lies[layer])
                    continue;
                const Stretch *stretch = StretchFor(
                    table, room, stand->object[layer],
                    y + stand->rise[layer], false);
                if (stretch && stretch->wet &&
                    (unsigned)stretch->wet * 2u >= stretch->tiles)
                    stand->sunk[layer] = stretch->deep;
            }
        }
    free(table);

    enum { NEAR = 8 };
    for (unsigned y = 0; y < high; y++)
        for (unsigned x = 0; x < wide; x++) {
            Lufia2Hd2dStand *stand = &tiles[(size_t)y * wide + x];
            for (int layer = 0; layer < 2; layer++) {
                const uint16_t id = stand->object[layer];
                if (!id || stand->lies[layer] || id >= reader->perch_room ||
                    !reader->perches[id])
                    continue;
                const unsigned under_row = y + stand->rise[layer] + 1u;
                if (under_row >= high)
                    continue;
                const Lufia2Hd2dStand *host = NULL;
                int host_layer = 0;
                for (unsigned apart = 0; apart <= NEAR && !host; apart++)
                    for (int side = 0; side < (apart ? 2 : 1) && !host;
                         side++) {
                        const int column = side ? (int)(x + apart)
                                                : (int)x - (int)apart;
                        if (column < 0 || column >= (int)wide)
                            continue;
                        /* Another column answers for this one only where the
                         * dormer itself stands on the same line there. */
                        if (apart) {
                            const Lufia2Hd2dStand *mate =
                                &tiles[(size_t)(under_row - 1u) * wide +
                                       (unsigned)column];
                            if (mate->object[0] != id && mate->object[1] != id)
                                continue;
                        }
                        const Lufia2Hd2dStand *under =
                            &tiles[(size_t)under_row * wide +
                                   (unsigned)column];
                        for (int k = 0; k < 2 && !host; k++) {
                            const int other = k ? 1 - layer : layer;
                            const uint16_t theirs = under->object[other];
                            if (theirs && theirs != id &&
                                !under->lies[other] &&
                                !(theirs < reader->perch_room &&
                                  reader->perches[theirs])) {
                                host = under;
                                host_layer = other;
                            }
                        }
                    }
                if (!host)
                    continue;
                const unsigned rows = host->rise[host_layer] + 1u;
                stand->on_rise[layer] = (uint8_t)(rows > 255u ? 255u : rows);
                stand->on_eave[layer] = host->eave[host_layer];
                stand->on_flat[layer] = host->flat[host_layer];
                stand->on_cap[layer][0] = host->cap[host_layer][0];
                stand->on_cap[layer][1] = host->cap[host_layer][1];
                stand->sunk[layer] = host->sunk[host_layer];
            }
        }
}

/* `12` or `12-20`, inclusive. */
static bool ReadRun(const char *word, unsigned *first, unsigned *last) {
    char *end;
    const unsigned long a = strtoul(word, &end, 10);
    if (end == word)
        return false;
    unsigned long b = a;
    if (*end == '-') {
        const char *second = end + 1;
        b = strtoul(second, &end, 10);
        if (end == second)
            return false;
    }
    if (*end || b < a)
        return false;
    *first = (unsigned)a;
    *last = (unsigned)b;
    return true;
}

static void ReadLine(Reader *reader, char *line) {
    char *save = NULL;
    const char *word = strtok_r(line, " \t\r\n", &save);
    if (!word || *word == '#')
        return;
    if (!strcmp(word, "map")) {
        const char *id = strtok_r(NULL, " \t\r\n", &save);
        const char *wide = strtok_r(NULL, " \t\r\n", &save);
        const char *high = strtok_r(NULL, " \t\r\n", &save);
        if (!id || !wide || !high || reader->tiles)
            return;
        const unsigned long cells_wide = strtoul(wide, NULL, 10);
        const unsigned long cells_high = strtoul(high, NULL, 10);
        if (!cells_wide || !cells_high || cells_wide > 256 ||
            cells_high > 256)
            return;
        reader->wide = (unsigned)cells_wide * 2u;
        reader->high = (unsigned)cells_high * 2u;
        reader->tiles = (Lufia2Hd2dStand *)calloc(
            (size_t)reader->wide * reader->high, sizeof *reader->tiles);
        reader->column_eave = (uint8_t *)calloc(reader->wide, 1);
    } else if (!strcmp(word, "object")) {
        CloseObject(reader);
        const char *kind = strtok_r(NULL, " \t\r\n", &save);
        reader->open = true;
        reader->mark_count = 0;
        reader->eave = LUFIA2_HD2D_NO_EAVE;
        reader->sink = 0;
        reader->perch = kind && !strcmp(kind, "dormer");
        if (reader->column_eave)
            memset(reader->column_eave, 0, reader->wide);
    } else if (!strcmp(word, "sink")) {
        const char *rows = strtok_r(NULL, " \t\r\n", &save);
        if (!rows || !reader->open)
            return;
        const unsigned long sink = strtoul(rows, NULL, 10);
        reader->sink =
            (uint8_t)(sink <= LUFIA2_HD2D_MAX_SINK ? sink : 0);
    } else if (!strcmp(word, "eave")) {
        const char *rows = strtok_r(NULL, " \t\r\n", &save);
        if (!rows || !reader->open)
            return;
        const unsigned long eave = strtoul(rows, NULL, 10);
        const bool sound = eave && eave < LUFIA2_HD2D_NO_EAVE;
        /* Alone it is the object's; with columns it is theirs. */
        const char *run = strtok_r(NULL, " \t\r\n", &save);
        if (!run)
            reader->eave = (uint8_t)(sound ? eave : LUFIA2_HD2D_NO_EAVE);
        for (; run; run = strtok_r(NULL, " \t\r\n", &save)) {
            unsigned first, last;
            if (!sound || !reader->column_eave ||
                !ReadRun(run, &first, &last))
                break;
            for (unsigned x = first; x <= last && x < reader->wide; x++)
                reader->column_eave[x] = (uint8_t)eave;
        }
    } else if (!strcmp(word, "row") || !strcmp(word, "foot")) {
        const bool foot = word[0] == 'f';
        const char *row_word = strtok_r(NULL, " \t\r\n", &save);
        if (!row_word || !reader->open || !reader->tiles)
            return;
        const unsigned long row = strtoul(row_word, NULL, 10);
        for (;;) {
            const char *run = strtok_r(NULL, " \t\r\n", &save);
            const char *layers =
                run && !foot ? strtok_r(NULL, " \t\r\n", &save) : NULL;
            unsigned first, last;
            if (!run || (!foot && !layers) || !ReadRun(run, &first, &last))
                break;
            uint8_t bits = 0;
            if (!foot)
                bits = *layers == 'l' ? LAYER_LOWER
                     : *layers == 'u' ? LAYER_UPPER
                     : *layers == 'b' ? LAYER_LOWER | LAYER_UPPER : 0;
            if (row >= reader->high)
                continue;
            for (unsigned x = first; x <= last && x < reader->wide; x++) {
                Mark *mark = AddMark(reader, x, (unsigned)row);
                if (!mark)
                    return;
                if (foot)
                    mark->foot = true;
                else
                    mark->layers |= bits;
            }
        }
    }
}

void Lufia2Hd2dObjectsFree(Lufia2Hd2dObjects *objects) {
    if (!objects)
        return;
    free((void *)objects->tiles);
    memset(objects, 0, sizeof *objects);
}

bool Lufia2Hd2dObjectsLoad(const char *path, Lufia2Hd2dObjects *objects) {
    memset(objects, 0, sizeof *objects);
    FILE *file = fopen(path, "r");
    if (!file)
        return false;
    Reader reader = {0};
    char line[LINE_BYTES];
    bool known = false, first = true;
    while (fgets(line, sizeof line, file)) {
        if (first) {
            first = false;
            known = !strncmp(line, "lufia2-hd2d-objects 1", 21);
            if (!known)
                break;
            continue;
        }
        ReadLine(&reader, line);
    }
    fclose(file);
    CloseObject(&reader);
    if (known && reader.tiles && reader.objects)
        Settle(&reader);
    free(reader.marks);
    free(reader.column_eave);
    free(reader.perches);
    if (!known || !reader.tiles || !reader.objects) {
        free(reader.tiles);
        return false;
    }
    objects->tiles = reader.tiles;
    objects->tiles_wide = reader.wide;
    objects->tiles_high = reader.high;
    objects->object_count = reader.objects;
    return true;
}

/* One map is kept: the one on the screen. */
static struct {
    int map_id;                  /* -1 before the first question */
    bool present;
    long long stamp, size;
    unsigned since_check;
    Lufia2Hd2dObjects objects;
} s_kept = {.map_id = -1};

static bool Stamp(const char *path, long long *stamp, long long *size) {
    struct stat info;
    if (stat(path, &info) != 0)
        return false;
    *stamp = (long long)info.st_mtime;
    *size = (long long)info.st_size;
    return true;
}

const Lufia2Hd2dObjects *Lufia2Hd2dObjectsFor(uint8_t map_id) {
    const bool same = s_kept.map_id == (int)map_id;
    if (same && ++s_kept.since_check < CHECK_EVERY)
        return s_kept.present ? &s_kept.objects : NULL;
    s_kept.since_check = 0;

    const char *directory = getenv("LUFIA2_HD2D_OBJECTS");
    if (!directory || !*directory)
        directory = s_directory;
    char path[1200];
    snprintf(path, sizeof path, "%s/map_%02X.txt", directory,
             (unsigned)map_id);
    long long stamp = 0, size = 0;
    const bool there = Stamp(path, &stamp, &size);
    if (same && there == s_kept.present &&
        (!there || (stamp == s_kept.stamp && size == s_kept.size)))
        return s_kept.present ? &s_kept.objects : NULL;

    Lufia2Hd2dObjectsFree(&s_kept.objects);
    s_kept.map_id = (int)map_id;
    s_kept.stamp = stamp;
    s_kept.size = size;
    s_kept.present = there && Lufia2Hd2dObjectsLoad(path, &s_kept.objects);
    if (s_kept.present)
        fprintf(stderr, "[hd2d] map %02X: %u object(s) from %s\n",
                (unsigned)map_id, s_kept.objects.object_count, path);
    return s_kept.present ? &s_kept.objects : NULL;
}
