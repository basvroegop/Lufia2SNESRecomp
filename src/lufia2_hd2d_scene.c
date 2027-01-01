#include "lufia2_hd2d.h"
#include "lufia2_hd2d_objects.h"
#include "lufia2_hd2d_shadow.h"
#include "lufia2_hd2d_town.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* World/interface split and actor extraction. No PPU and no GL in here: the
 * input is a captured frame, the output is three pictures and a list. */

enum {
    SCENE_PIXELS = LUFIA2_HD2D_MAX_WIDTH * LUFIA2_HD2D_HEIGHT,
    /* A field's actor picture reaches this far past the frame: beside it
     * for whoever stands in the view's widened margins, and above it for
     * the heads of those who stand at its top. */
    CAST_BESIDE = 64,
    CAST_ABOVE = 48,
    /* In a town built in 3D the game is asked for actors further out
     * (LUFIA2_HD2D_TOWN_*), and the picture reaches past those by a sprite
     * of 32 pixels: a pair of 16 wide drawn from 8 left of its place, the
     * head 33 rows above it. Below that, a strip where actors that overlap
     * another are drawn again, each on its own. */
    TOWN_CAST_BESIDE = LUFIA2_HD2D_TOWN_BESIDE + 24,
    TOWN_CAST_ABOVE = LUFIA2_HD2D_TOWN_ABOVE + 40,
    TOWN_CAST_BELOW = LUFIA2_HD2D_TOWN_BELOW + 32,
    CAST_APART = 64,
    CAST_PIXELS = (LUFIA2_HD2D_MAX_WIDTH + 2 * TOWN_CAST_BESIDE) *
                  (LUFIA2_HD2D_HEIGHT + TOWN_CAST_ABOVE + TOWN_CAST_BELOW +
                   CAST_APART),
    /* One 5-bit colour step is 8; the PPU halves before it expands. */
    COLOUR_TOLERANCE = 10,
    SAME_TOLERANCE = 2,
    /* Enemy pictures idle a pixel or two around their record. */
    ENEMY_SLACK = 4,
    /* A flash or dissolve reaches a little past the picture. */
    ENEMY_EFFECT_SLACK = 16,
    FLOATER_MAX_HEIGHT = 12,
    /* Drawn this far or more above its owner's feet, a thing is carried. */
    CARRIED_ABOVE_FEET = 3,
    /* Rows its own place may be off its carrier's. */
    CARRY_LAG = 6,
    /* How far over a head a thing thrown up still belongs before the body. */
    THROWN_ABOVE = 28,
    HERO_FIRST_PALETTE = 4,
    /* Interface coverage that counts as a panel behind a party member. */
    PANEL_ALPHA = 64,
    /* The status bar spans the picture and is at least this tall. */
    STATUS_BAR_MIN_COLUMNS = 224,
    STATUS_BAR_MIN_ROWS = 24,
    /* And at most this. */
    STATUS_BAR_ROWS = 56,
};

static uint8_t s_background[SCENE_PIXELS * 4];
static uint8_t s_actors[CAST_PIXELS * 4];
/* Where the actor picture lies: picture column and row of its first pixel,
 * and its size. The frame itself, except on a field. */
static struct {
    int x, y;
    int width, height;
} s_cast;

static void SetCast(Lufia2Hd2dScene *scene, int x, int y, int width,
                    int height) {
    s_cast.x = x;
    s_cast.y = y;
    s_cast.width = width;
    s_cast.height = height;
    scene->actors_x = x;
    scene->actors_y = y;
    scene->actors_width = (unsigned)width;
    scene->actors_height = (unsigned)height;
}

/* The actor pixel at a picture column and row inside the cast. */
static inline uint8_t *ActorAt(int x, int y) {
    return s_actors + ((size_t)(y - s_cast.y) * (size_t)s_cast.width +
                       (size_t)(x - s_cast.x)) * 4u;
}
static uint8_t s_interface[SCENE_PIXELS * 4];
/* World-only composite the interface is measured against, R,G,B per pixel. */
static uint8_t s_world[SCENE_PIXELS * 3];

static inline unsigned Alpha(uint32_t argb) { return argb >> 24; }

static inline void PutRgba(uint8_t *out, uint32_t argb) {
    out[0] = (uint8_t)(argb >> 16);
    out[1] = (uint8_t)(argb >> 8);
    out[2] = (uint8_t)argb;
    out[3] = (uint8_t)(argb >> 24);
}

static bool InEnemyRect(const Lufia2Hd2dFrame *frame, int x, int y,
                        int slack) {
    for (unsigned i = 0; i < frame->enemy_count; i++) {
        const Lufia2Hd2dEnemy *enemy = &frame->enemies[i];
        if (x >= enemy->x - slack && x < enemy->x + enemy->width + slack &&
            y >= enemy->y - slack && y < enemy->y + enemy->height + slack)
            return true;
    }
    return false;
}

/* BG2 belongs to the world only while the battle draws its enemies there.
 * Sprites are masked off the status bar's raster band, which keeps that bar
 * with the interface; colour math on BG2 means a translucent window unless
 * the pixel sits on an enemy, where it is a flash or a dissolve. */
static bool Bg2IsWorld(const Lufia2Hd2dFrame *frame, int screen_x, int y) {
    const Lufia2Hd2dLine *line = &frame->lines[y];
    if (!frame->enemies_on_bg2 || (line->main_enable & 0x12u) != 0x12u)
        return false;
    return !(line->cgadsub & 0x02u) ||
           InEnemyRect(frame, screen_x, y, ENEMY_EFFECT_SLACK);
}

static inline int Clamp255(int value) {
    return value < 0 ? 0 : value > 255 ? 255 : value;
}

static bool SameColour(uint32_t a, uint32_t b) {
    for (int shift = 0; shift < 24; shift += 8)
        if (abs((int)((a >> shift) & 0xff) - (int)((b >> shift) & 0xff)) >
            SAME_TOLERANCE)
            return false;
    return true;
}

/* The overlay that turns the world colour into the authentic one. `plain`
 * is the pixel an interface layer holds here, if any: where the authentic
 * frame shows exactly that, it is that layer, opaque, whatever colour math
 * the scanline has switched on for the layers around it. */
static void SolveInterface(const uint8_t world[3], uint32_t flat,
                           uint32_t plain, const Lufia2Hd2dLine *line,
                           uint8_t out[4]) {
    const int f[3] = {(int)((flat >> 16) & 0xff), (int)((flat >> 8) & 0xff),
                      (int)(flat & 0xff)};
    int difference = 0;
    for (int c = 0; c < 3; c++) {
        const int d = abs(f[c] - world[c]);
        if (d > difference) difference = d;
    }
    out[0] = out[1] = out[2] = out[3] = 0;
    if (difference <= SAME_TOLERANCE)
        return;
    if (Alpha(plain) && SameColour(flat, plain)) {
        out[0] = (uint8_t)f[0];
        out[1] = (uint8_t)f[1];
        out[2] = (uint8_t)f[2];
        out[3] = 255;
        return;
    }

    const bool math = (line->cgadsub & 0x3fu) != 0;
    const bool half = (line->cgadsub & 0x40u) != 0;
    const bool subtract = (line->cgadsub & 0x80u) != 0;

    if (math && half && !subtract) {
        /* flat = (world + other) / 2: the other colour at half coverage. */
        int other[3];
        bool fits = true;
        for (int c = 0; c < 3; c++) {
            other[c] = 2 * f[c] - world[c];
            if (other[c] < -COLOUR_TOLERANCE ||
                other[c] > 255 + COLOUR_TOLERANCE)
                fits = false;
        }
        if (fits) {
            for (int c = 0; c < 3; c++)
                out[c] = (uint8_t)(Clamp255(other[c]) / 2);
            out[3] = 128;
            return;
        }
    } else if (math && !half && !subtract) {
        /* flat = world + other: light, no coverage. */
        bool fits = true;
        for (int c = 0; c < 3; c++)
            if (f[c] - world[c] < -COLOUR_TOLERANCE) fits = false;
        if (fits) {
            for (int c = 0; c < 3; c++)
                out[c] = (uint8_t)Clamp255(f[c] - world[c]);
            return;
        }
    } else if (math && subtract) {
        /* A darkening: black at the coverage that dims this much. */
        const int lum_f = f[0] * 2 + f[1] * 5 + f[2];
        const int lum_w = world[0] * 2 + world[1] * 5 + world[2];
        if (lum_w > 64 && lum_f <= lum_w) {
            out[3] = (uint8_t)(255 - 255 * lum_f / lum_w);
            return;
        }
    }

    out[0] = (uint8_t)f[0];
    out[1] = (uint8_t)f[1];
    out[2] = (uint8_t)f[2];
    out[3] = 255;
}

typedef struct Box {
    int x0, y0, x1, y1;      /* picture coordinates, exclusive end */
} Box;

static Box InCast(Box box) {
    if (box.x0 < s_cast.x) box.x0 = s_cast.x;
    if (box.y0 < s_cast.y) box.y0 = s_cast.y;
    if (box.x1 > s_cast.x + s_cast.width) box.x1 = s_cast.x + s_cast.width;
    if (box.y1 > s_cast.y + s_cast.height) box.y1 = s_cast.y + s_cast.height;
    return box;
}

/* Tight bounds of the opaque actor pixels inside `box`. */
static bool TightBox(Box box, Box *tight) {
    box = InCast(box);
    Box found = {INT16_MAX, INT16_MAX, INT16_MIN, INT16_MIN};
    for (int y = box.y0; y < box.y1; y++) {
        const uint8_t *row = ActorAt(box.x0, y);
        for (int x = box.x0; x < box.x1; x++, row += 4) {
            if (!row[3])
                continue;
            if (x < found.x0) found.x0 = x;
            if (x >= found.x1) found.x1 = x + 1;
            if (y < found.y0) found.y0 = y;
            if (y >= found.y1) found.y1 = y + 1;
        }
    }
    if (found.x1 == INT16_MIN)
        return false;
    *tight = found;
    return true;
}

/* While commands are chosen each party member is drawn inside its own
 * status card: a portrait on a panel, not someone standing in the room. The
 * panel shows around the sprite as interface coverage. Battle only, where
 * the actor picture is the frame. */
static bool OnPanel(const Lufia2Hd2dScene *scene, Box box) {
    unsigned around = 0, panel = 0;
    for (int y = box.y0; y < box.y1; y++) {
        const size_t row = (size_t)y * scene->width;
        for (int x = box.x0; x < box.x1; x++) {
            if (ActorAt(x, y)[3])
                continue;
            around++;
            if (s_interface[(row + (size_t)x) * 4 + 3] >= PANEL_ALPHA)
                panel++;
        }
    }
    return around && panel * 2u >= around;
}

/* Hands the actor pixels in `box` over to the interface, as they are. */
static void MoveToInterface(const Lufia2Hd2dScene *scene, Box box) {
    for (int y = box.y0; y < box.y1; y++) {
        const size_t row = (size_t)y * scene->width;
        for (int x = box.x0; x < box.x1; x++) {
            uint8_t *actor = ActorAt(x, y);
            if (!actor[3])
                continue;
            memcpy(s_interface + (row + (size_t)x) * 4, actor, 4);
            memset(actor, 0, 4);
        }
    }
}

/* Takes the actor pixels in `box` out of the scene. */
static void Remove(Box box) {
    box = InCast(box);
    for (int y = box.y0; y < box.y1; y++)
        memset(ActorAt(box.x0, y), 0, (size_t)(box.x1 - box.x0) * 4u);
}

/* Draws one OAM entry at brightness `level` into a picture whose rows are
 * `pitch` pixels apart and whose first pixel is the frame's column `left`,
 * row `top`. */
static void PutSprite(const Lufia2Hd2dFrame *frame,
                      const Lufia2Hd2dSprite *sprite, unsigned level,
                      uint8_t *rgba, size_t pitch, int left, int top,
                      int width, int height) {
    enum { WORDS = 16 };
    const uint16_t *colours =
        frame->sprite_cgram + (unsigned)sprite->palette * 16u;
    const unsigned chars = frame->sprite_chars[(sprite->tile >> 8) & 1u];
    const int at_x = (int)frame->native_x + sprite->x - left;
    const int at_y = sprite->y - top;
    for (int y = 0; y < sprite->height; y++) {
        const int row = at_y + y;
        if (row < 0 || row >= height)
            continue;
        const unsigned sy = (unsigned)(
            sprite->flip & 2u ? sprite->height - 1 - y : y);
        for (int x = 0; x < sprite->width; x++) {
            const int column = at_x + x;
            if (column < 0 || column >= width)
                continue;
            const unsigned sx = (unsigned)(
                sprite->flip & 1u ? sprite->width - 1 - x : x);
            /* Characters lie sixteen to a row; a sprite's go across and
             * down from its first, each way wrapping on its own. */
            const unsigned tile =
                ((sprite->tile + (sx >> 3)) & 0x0fu) |
                (((sprite->tile >> 4) + (sy >> 3)) & 0x0fu) << 4;
            const unsigned at = chars + tile * WORDS + (sy & 7u);
            const uint16_t low = frame->vram[at & 0x7fffu];
            const uint16_t high = frame->vram[(at + 8u) & 0x7fffu];
            const unsigned bit = 7u - (sx & 7u);
            const unsigned index =
                ((low >> bit) & 1u) | (((low >> (8u + bit)) & 1u) << 1) |
                (((high >> bit) & 1u) << 2) |
                (((high >> (8u + bit)) & 1u) << 3);
            if (!index)
                continue;
            const unsigned colour = colours[index];
            uint8_t *out = rgba + ((size_t)row * pitch + (size_t)column) * 4u;
            out[0] = (uint8_t)((colour & 0x1fu) * 255u / 31u * level / 15u);
            out[1] = (uint8_t)(((colour >> 5) & 0x1fu) * 255u / 31u * level /
                               15u);
            out[2] = (uint8_t)(((colour >> 10) & 0x1fu) * 255u / 31u * level /
                               15u);
            out[3] = 255;
        }
    }
}

/* A field's sprites, drawn from OAM: the last entry first, so that the
 * first ends up on top, as on the PPU. */
static void DrawSprites(const Lufia2Hd2dFrame *frame) {
    if (!frame->vram)
        return;
    for (unsigned n = frame->sprite_count; n-- > 0;)
        PutSprite(frame, &frame->sprites[n], frame->brightness, s_actors,
                  (size_t)s_cast.width, s_cast.x, s_cast.y, s_cast.width,
                  s_cast.height);
}

/* Which OAM entries make up each actor that BuildActors found: the first
 * entry of the group each entry belongs to, by entry, and that of each
 * actor, by actor; NO_GROUP for an enemy and for the pixels nobody claimed. */
enum { NO_GROUP = 0xff };
static uint8_t s_entry_group[LUFIA2_HD2D_OAM_SLOTS];
static uint8_t s_actor_group[LUFIA2_HD2D_MAX_ACTORS];
/* The game's actor each actor's sprites belong to, as the frame records it
 * (slot + 1); 0 where they belong to none known, or to more than one. */
static uint8_t s_actor_owner[LUFIA2_HD2D_MAX_ACTORS];
/* Where its owner's feet end (picture row), with an owner; whether it is
 * made of loose entries only (no grid of a body). */
static int16_t s_actor_feet[LUFIA2_HD2D_MAX_ACTORS];
static bool s_actor_loose[LUFIA2_HD2D_MAX_ACTORS];

static void AddActor(Lufia2Hd2dScene *scene, Lufia2Hd2dActorKind kind,
                     Box box) {
    if (scene->actor_count == LUFIA2_HD2D_MAX_ACTORS)
        return;
    s_actor_group[scene->actor_count] = NO_GROUP;
    s_actor_owner[scene->actor_count] = 0;
    s_actor_feet[scene->actor_count] = 0;
    s_actor_loose[scene->actor_count] = false;
    Lufia2Hd2dActor *actor = &scene->actor[scene->actor_count++];
    actor->kind = kind;
    actor->x0 = (int16_t)box.x0;
    actor->y0 = (int16_t)box.y0;
    actor->x1 = (int16_t)box.x1;
    actor->y1 = (int16_t)box.y1;
    actor->foot = (int16_t)box.y1;
    actor->picture_dx = actor->picture_dy = 0;
    actor->owner = 0;
    actor->loose = actor->over = actor->falls = false;
    actor->fallen = 0;
    actor->jumps = false;
    actor->place = 0;
}

static unsigned Root(uint8_t *parent, unsigned i) {
    while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
    }
    return i;
}

/* Is sprite `index` the tile `column`, `row` of the grid that starts at
 * sprite `first`? */
static bool GridMate(const Lufia2Hd2dFrame *frame, const bool *used,
                     unsigned first, unsigned index, unsigned column,
                     unsigned row) {
    if (index >= frame->sprite_count || !used[index])
        return false;
    const Lufia2Hd2dSprite *a = &frame->sprites[first];
    const Lufia2Hd2dSprite *b = &frame->sprites[index];
    return b->slot == a->slot + (index - first) && b->width == a->width &&
           b->height == a->height && b->palette == a->palette &&
           b->priority == a->priority &&
           b->x == a->x + (int)(column * a->width) &&
           b->y == a->y + (int)(row * a->height);
}

/* Number of sprites, from `first` on, that form one row-major tile grid. */
static unsigned GridTiles(const Lufia2Hd2dFrame *frame, const bool *used,
                          unsigned first) {
    unsigned columns = 1;
    while (GridMate(frame, used, first, first + columns, columns, 0))
        columns++;
    unsigned rows = 1;
    for (;;) {
        unsigned column = 0;
        while (column < columns &&
               GridMate(frame, used, first, first + rows * columns + column,
                        column, rows))
            column++;
        if (column < columns)
            break;
        rows++;
    }
    return columns * rows;
}

/* On a map: does the game draw loose tile `behind` behind a body that it
 * draws loose tile `before` in front of (its grid comes between the two in
 * OAM)? Then they are no one thing, though they touch: of two bombs, or of
 * the fires round one, those beyond Maxim came before his head (C4, C6). */
static bool BodyBetween(const Lufia2Hd2dFrame *frame, const bool *gridded,
                        unsigned before, unsigned behind) {
    if (frame->kind != LUFIA2_HD2D_MAP)
        return false;
    const Lufia2Hd2dSprite *b = &frame->sprites[behind];
    for (unsigned k = before + 1; k < behind; k++) {
        const Lufia2Hd2dSprite *body = &frame->sprites[k];
        /* The icons of the tools are no figure. */
        if (frame->sprite_owner[k] > 40 && body->priority >= 3)
            continue;
        if (gridded[k] && b->x < body->x + body->width &&
            body->x < b->x + b->width && b->y < body->y + body->height &&
            body->y < b->y + b->height)
            return true;
    }
    return false;
}

static void BuildActors(const Lufia2Hd2dFrame *frame,
                        Lufia2Hd2dScene *scene) {
    const int native_x = (int)frame->native_x;
    scene->actor_count = 0;

    /* Enemies: one billboard per battle record, whichever layer holds it. */
    for (unsigned i = 0; i < frame->enemy_count; i++) {
        const Lufia2Hd2dEnemy *enemy = &frame->enemies[i];
        const Box box = {
            native_x + enemy->x - ENEMY_SLACK, enemy->y - ENEMY_SLACK,
            native_x + enemy->x + enemy->width + ENEMY_SLACK,
            enemy->y + enemy->height + ENEMY_SLACK,
        };
        Box tight;
        if (TightBox(box, &tight))
            AddActor(scene, LUFIA2_HD2D_ACTOR_ENEMY, tight);
    }
    const unsigned enemy_actors = scene->actor_count;

    /* Everything else on OBJ. A body is a grid of equal tiles in
     * consecutive OAM slots, row by row, and that grid is one object however
     * closely the next one stands: party members line up shoulder to
     * shoulder. Loose tiles -- damage digits, a cursor -- join whatever
     * loose tile they touch. */
    uint8_t parent[LUFIA2_HD2D_OAM_SLOTS];
    bool used[LUFIA2_HD2D_OAM_SLOTS], gridded[LUFIA2_HD2D_OAM_SLOTS];
    for (unsigned i = 0; i < frame->sprite_count; i++) {
        const Lufia2Hd2dSprite *sprite = &frame->sprites[i];
        parent[i] = (uint8_t)i;
        gridded[i] = false;
        used[i] = !InEnemyRect(frame, sprite->x + sprite->width / 2,
                               sprite->y + sprite->height / 2, ENEMY_SLACK);
    }
    for (unsigned i = 0; i < frame->sprite_count;) {
        const unsigned tiles = used[i] ? GridTiles(frame, used, i) : 1u;
        for (unsigned k = 0; tiles > 1u && k < tiles; k++) {
            parent[i + k] = (uint8_t)i;
            gridded[i + k] = true;
        }
        i += tiles;
    }
    for (unsigned i = 0; i < frame->sprite_count; i++) {
        if (!used[i] || gridded[i]) continue;
        const Lufia2Hd2dSprite *a = &frame->sprites[i];
        for (unsigned j = i + 1; j < frame->sprite_count; j++) {
            if (!used[j] || gridded[j]) continue;
            const Lufia2Hd2dSprite *b = &frame->sprites[j];
            if (a->x <= b->x + b->width && b->x <= a->x + a->width &&
                a->y <= b->y + b->height && b->y <= a->y + a->height &&
                !BodyBetween(frame, gridded, i, j))
                parent[Root(parent, j)] = (uint8_t)Root(parent, i);
        }
    }
    for (unsigned i = 0; i < frame->sprite_count; i++)
        s_entry_group[i] = used[i] ? (uint8_t)Root(parent, i) : NO_GROUP;
    for (unsigned i = 0; i < frame->sprite_count; i++) {
        if (!used[i] || Root(parent, i) != i)
            continue;
        Box cluster = {0, 0, 0, 0};
        bool any = false, hero = false, loose = true, over = true;
        int owner = -1, feet = 0;
        for (unsigned j = i; j < frame->sprite_count; j++) {
            if (!used[j] || Root(parent, j) != i)
                continue;
            const Lufia2Hd2dSprite *sprite = &frame->sprites[j];
            const Box box = {native_x + sprite->x, sprite->y,
                             native_x + sprite->x + sprite->width,
                             sprite->y + sprite->height};
            Box tight;
            if (!TightBox(box, &tight))
                continue;
            const int whose = frame->sprite_owner[j];
            /* A body between a figure and a thing the party uses is the
             * figure's: the shadow of a jump, a thing of its own in the same
             * place, took Maxim's head and with it the jump (map 8C). */
            const bool body = gridded[j] && frame->kind == LUFIA2_HD2D_MAP;
            if (body && owner > 40 && whose > 0 && whose <= 40)
                owner = -1;
            if (owner < 0)
                feet = frame->sprite_owner_feet[j];
            if (!(body && whose > 40 && owner > 0 && owner <= 40))
                owner = owner < 0 || owner == whose ? whose : 0;
            loose = loose && !gridded[j];
            over = over && whose > 40 && sprite->priority >= 3;
            if (!any) {
                cluster = tight;
                any = true;
            } else {
                if (tight.x0 < cluster.x0) cluster.x0 = tight.x0;
                if (tight.y0 < cluster.y0) cluster.y0 = tight.y0;
                if (tight.x1 > cluster.x1) cluster.x1 = tight.x1;
                if (tight.y1 > cluster.y1) cluster.y1 = tight.y1;
            }
            /* Battle keeps the party on the upper palettes; on a map
             * whatever is drawn stands on the ground. */
            if (sprite->palette >= HERO_FIRST_PALETTE ||
                frame->kind != LUFIA2_HD2D_BATTLE)
                hero = true;
        }
        if (!any)
            continue;
        /* Party members use the upper palettes; the cursor, damage digits
         * and effect sprites do not, and neither stands on anything. */
        const bool floater =
            !hero || cluster.y1 - cluster.y0 <= FLOATER_MAX_HEIGHT;
        if (!floater && frame->kind == LUFIA2_HD2D_BATTLE) {
            /* A battle comes up with the party standing where its status
             * cards are about to be drawn. Until they are, it is nowhere:
             * not yet in a card and not out on the floor. */
            if (frame->battle_opening) {
                Remove(cluster);
                continue;
            }
            if (OnPanel(scene, cluster)) {
                MoveToInterface(scene, cluster);
                continue;
            }
        }
        const unsigned added = scene->actor_count;
        AddActor(scene, floater ? LUFIA2_HD2D_ACTOR_FLOATER
                                : LUFIA2_HD2D_ACTOR_HERO, cluster);
        if (scene->actor_count > added) {
            s_actor_group[added] = (uint8_t)i;
            s_actor_owner[added] = (uint8_t)(owner > 0 ? owner : 0);
            s_actor_feet[added] = (int16_t)feet;
            s_actor_loose[added] = loose;
            scene->actor[added].owner = s_actor_owner[added];
            scene->actor[added].loose = loose;
            scene->actor[added].over = over && frame->kind == LUFIA2_HD2D_MAP;
            scene->actor[added].place = (int16_t)feet;
            scene->actor[added].jumps =
                owner > 0 && owner <= LUFIA2_HD2D_JUMP_SLOTS &&
                frame->actor_jumps[owner - 1];
        }
    }

    /* World pixels nobody claimed, such as an effect drawn on BG2, still
     * have to be drawn: one catch-all billboard. */
    {
        Box rest = {INT16_MAX, INT16_MAX, INT16_MIN, INT16_MIN};
        for (int y = s_cast.y; y < s_cast.y + s_cast.height; y++) {
            const uint8_t *row = ActorAt(s_cast.x, y);
            for (int x = s_cast.x; x < s_cast.x + s_cast.width;
                 x++, row += 4) {
                if (!row[3])
                    continue;
                bool covered = false;
                for (unsigned i = 0; i < scene->actor_count && !covered; i++) {
                    const Lufia2Hd2dActor *actor = &scene->actor[i];
                    covered = x >= actor->x0 && x < actor->x1 &&
                              y >= actor->y0 && y < actor->y1;
                }
                if (covered)
                    continue;
                if (x < rest.x0) rest.x0 = x;
                if (x >= rest.x1) rest.x1 = x + 1;
                if (y < rest.y0) rest.y0 = y;
                if (y >= rest.y1) rest.y1 = y + 1;
            }
        }
        if (rest.x1 != INT16_MIN)
            AddActor(scene, LUFIA2_HD2D_ACTOR_FLOATER, rest);
    }

    /* A floater takes the footing of whoever it hovers by. One that is an
     * actor of its own on a field (a small monster, a thing thrown), with
     * no body drawn apart from it, stands on its own feet: it took those of
     * whoever stood nearest, at any distance, and rose as they walked off
     * south (grot05 round 10: the lizard in the trench hall, 11 high, on
     * Maxim's feet as he went down the ladder). Its own pieces it hovers
     * by stay its footing. */
    for (unsigned i = enemy_actors; i < scene->actor_count; i++) {
        Lufia2Hd2dActor *floater = &scene->actor[i];
        /* A loose thing drawn above the feet of the actor it belongs to is
         * carried, held or thrown there, and stands on those feet, a pixel
         * before them, as the game draws it over a carrier (round 11: a pot
         * Maxim lifts over his head stood on its own bottom, behind his
         * head; a pot set down by a wall, drawn 20 above its place, stood
         * inside the wall; an arrow stood 9 behind its archer's hand). */
        if ((s_actor_loose[i] ||
             floater->kind == LUFIA2_HD2D_ACTOR_FLOATER) &&
            s_actor_owner[i] &&
            s_actor_feet[i] > floater->y1 + CARRIED_ABOVE_FEET) {
            floater->foot = (int16_t)(s_actor_feet[i] + 1);
            continue;
        }
        if (floater->kind != LUFIA2_HD2D_ACTOR_FLOATER)
            continue;
        const uint8_t owner = s_actor_owner[i];
        bool body = false;
        for (unsigned j = 0; owner && j < scene->actor_count && !body; j++)
            body = scene->actor[j].kind != LUFIA2_HD2D_ACTOR_FLOATER &&
                   s_actor_owner[j] == owner;
        if (owner && !body)
            continue;
        const int cx = (floater->x0 + floater->x1) / 2;
        const int cy = (floater->y0 + floater->y1) / 2;
        long best = -1;
        int foot = floater->y1 + 16;
        for (unsigned j = 0; j < scene->actor_count; j++) {
            const Lufia2Hd2dActor *other = &scene->actor[j];
            if (other->kind == LUFIA2_HD2D_ACTOR_FLOATER ||
                (owner && s_actor_owner[j] != owner))
                continue;
            const long dx = (other->x0 + other->x1) / 2 - cx;
            const long dy = (other->y0 + other->y1) / 2 - cy;
            const long distance = dx * dx + dy * dy;
            if (best < 0 || distance < best) {
                best = distance;
                foot = other->foot;
            }
        }
        floater->foot = (int16_t)(foot > floater->y1 ? foot : floater->y1);
    }
}

/* The hookshot's chain and claw, thrown up or down the picture: one long
 * narrow thing in line with who throws it. It runs along the ground; stood
 * up as something held it reached past the stake it takes hold of (map 41). */
static bool IsChain(const Lufia2Hd2dFrame *frame,
                    const Lufia2Hd2dScene *scene,
                    const Lufia2Hd2dActor *thing) {
    enum { CHAIN_LONG = 32, CHAIN_WIDE = 18, CHAIN_REACH = 16 };
    const int high = thing->y1 - thing->y0, wide = thing->x1 - thing->x0;
    if (frame->kind != LUFIA2_HD2D_MAP || !thing->loose ||
        high < CHAIN_LONG || wide > CHAIN_WIDE)
        return false;
    for (unsigned j = 0; j < scene->actor_count; j++) {
        const Lufia2Hd2dActor *body = &scene->actor[j];
        if (!body->loose && body->kind == LUFIA2_HD2D_ACTOR_HERO &&
            abs(body->x0 + body->x1 - thing->x0 - thing->x1) <= 8 &&
            ((thing->y0 < body->y0 && thing->y1 >= body->y0 - CHAIN_REACH &&
              thing->y1 < body->y1) ||
             (thing->y1 > body->y1 && thing->y0 <= body->y1 + CHAIN_REACH &&
              thing->y0 > body->y0)))
            return true;
    }
    return false;
}

/* The stroke of a sword: two sprites wide, drawn for the one whose body
 * comes before it in OAM. */
static bool IsStrokeOf(const Lufia2Hd2dFrame *frame, unsigned stroke,
                       unsigned body) {
    enum { STROKE_WIDE = 32 };
    int x0 = INT16_MAX, x1 = INT16_MIN;
    bool shared = false;
    if (s_actor_group[stroke] == NO_GROUP || s_actor_group[body] == NO_GROUP)
        return false;
    for (unsigned i = 0; i < frame->sprite_count; i++) {
        const Lufia2Hd2dSprite *sprite = &frame->sprites[i];
        if (s_entry_group[i] != s_actor_group[stroke])
            continue;
        if (sprite->x < x0) x0 = sprite->x;
        if (sprite->x + sprite->width > x1) x1 = sprite->x + sprite->width;
        for (unsigned j = 0; j < frame->sprite_count && !shared; j++)
            shared = s_entry_group[j] == s_actor_group[body] &&
                     frame->sprite_owner[i] &&
                     frame->sprite_owner[i] == frame->sprite_owner[j];
    }
    return shared && x1 - x0 >= STROKE_WIDE;
}

/* A billboard cut from the actor picture takes along whatever else is
 * drawn inside its box, and lacks what of it another actor covers there:
 * seen by a camera that is not the game's, pieces of one stand on the
 * other. So in a town built in 3D an actor whose sprites share their place
 * with another's is drawn again, from its own sprites alone and with its
 * drawn shadow taken out as from the whole picture, into the strip below
 * the picture, and stands there whole; the depth test does the covering.
 * One that does not fit keeps its box. */
/* Returns the first column of the strip left free. */
static int DrawApart(const Lufia2Hd2dFrame *frame, Lufia2Hd2dScene *scene) {
    static Lufia2Hd2dFrame alone;
    const int native_x = (int)frame->native_x;
    const int strip_y = s_cast.y + s_cast.height;
    const size_t pitch = (size_t)s_cast.width;
    int strip_x = s_cast.x;
    bool copied = false;
    for (unsigned a = 0; a < scene->actor_count; a++) {
        Lufia2Hd2dActor *actor = &scene->actor[a];
        const unsigned group = s_actor_group[a];
        if (actor->kind != LUFIA2_HD2D_ACTOR_HERO || group == NO_GROUP)
            continue;
        Box own = {INT16_MAX, INT16_MAX, INT16_MIN, INT16_MIN};
        for (unsigned i = 0; i < frame->sprite_count; i++) {
            const Lufia2Hd2dSprite *sprite = &frame->sprites[i];
            if (s_entry_group[i] != group)
                continue;
            if (native_x + sprite->x < own.x0) own.x0 = native_x + sprite->x;
            if (sprite->y < own.y0) own.y0 = sprite->y;
            if (native_x + sprite->x + sprite->width > own.x1)
                own.x1 = native_x + sprite->x + sprite->width;
            if (sprite->y + sprite->height > own.y1)
                own.y1 = sprite->y + sprite->height;
        }
        bool shared = false;
        for (unsigned i = 0; i < frame->sprite_count && !shared; i++) {
            const Lufia2Hd2dSprite *sprite = &frame->sprites[i];
            shared = s_entry_group[i] != group &&
                     native_x + sprite->x < own.x1 &&
                     native_x + sprite->x + sprite->width > own.x0 &&
                     sprite->y < own.y1 && sprite->y + sprite->height > own.y0;
        }
        const int wide = own.x1 - own.x0, high = own.y1 - own.y0;
        if (!shared || high > CAST_APART ||
            strip_x + wide > s_cast.x + s_cast.width)
            continue;

        if (!copied) {
            alone = *frame;
            copied = true;
        }
        alone.sprite_count = 0;
        for (unsigned i = 0; i < frame->sprite_count; i++)
            if (s_entry_group[i] == group) {
                alone.sprites[alone.sprite_count] = frame->sprites[i];
                alone.sprite_keeps_shadow[alone.sprite_count] =
                    frame->sprite_keeps_shadow[i];
                alone.sprite_count++;
            }
        uint8_t *rgba = ActorAt(strip_x, strip_y);
        for (unsigned n = alone.sprite_count; n-- > 0;)
            PutSprite(&alone, &alone.sprites[n], frame->brightness, rgba,
                      pitch, own.x0, own.y0, wide, high);
        Lufia2Hd2dShadowStrip(&alone, alone.sprite_keeps_shadow, rgba, pitch,
                              own.x0, own.y0, wide, high);

        Box tight = {INT16_MAX, INT16_MAX, INT16_MIN, INT16_MIN};
        for (int y = 0; y < high; y++)
            for (int x = 0; x < wide; x++) {
                if (!rgba[((size_t)y * pitch + (size_t)x) * 4u + 3u])
                    continue;
                if (own.x0 + x < tight.x0) tight.x0 = own.x0 + x;
                if (own.x0 + x >= tight.x1) tight.x1 = own.x0 + x + 1;
                if (own.y0 + y < tight.y0) tight.y0 = own.y0 + y;
                if (own.y0 + y >= tight.y1) tight.y1 = own.y0 + y + 1;
            }
        if (tight.x1 == INT16_MIN)
            continue;
        /* What is carried keeps standing on its carrier's feet. */
        const int carried = actor->foot - actor->y1;
        actor->x0 = (int16_t)tight.x0;
        actor->y0 = (int16_t)tight.y0;
        actor->x1 = (int16_t)tight.x1;
        actor->y1 = (int16_t)tight.y1;
        actor->foot = (int16_t)(tight.y1 + carried);
        actor->picture_dx = (int16_t)(strip_x - own.x0);
        actor->picture_dy = (int16_t)(strip_y - own.y0);
        /* A column left empty, so that no tap reaches the next one. */
        strip_x += wide + 1;
    }
    /* What is carried over a head stands before its carrier's picture. It is
     * an actor of its own whose place runs a step behind the carrier's, and
     * his picture's last row goes up and down as he turns and walks: on its
     * own feet a pot went behind his hair every other step. And what is
     * held before the body (a bomb about to be laid) ends above his feet
     * and yet comes before him in OAM: the game draws it over him, so it
     * stands before him. */
    for (unsigned i = 0; i < scene->actor_count; i++) {
        Lufia2Hd2dActor *thing = &scene->actor[i];
        if (!(thing->loose || thing->kind == LUFIA2_HD2D_ACTOR_FLOATER)) {
            /* A figure the game draws over one it does not stand below is
             * held there too, and is as wide as it likes: the dish Tia
             * carries in over her head and throws up (map 04) stood behind
             * her, in the stove and the wall. */
            if (frame->kind != LUFIA2_HD2D_MAP ||
                thing->kind != LUFIA2_HD2D_ACTOR_HERO || thing->jumps)
                continue;
            int before = thing->foot;
            for (unsigned j = i + 1; j < scene->actor_count; j++) {
                const Lufia2Hd2dActor *body = &scene->actor[j];
                if (!body->loose && !body->jumps &&
                    body->kind == LUFIA2_HD2D_ACTOR_HERO &&
                    abs(body->x0 + body->x1 - thing->x0 - thing->x1) <= 16 &&
                    thing->y1 >= body->y0 - THROWN_ABOVE &&
                    thing->foot <= body->foot && before <= body->foot)
                    before = body->foot + 1;
            }
            /* The stroke of a sword past his head goes just behind him: on
             * its own lower edge it stood in the wall he strikes (82). */
            for (unsigned j = 0; j < i; j++) {
                const Lufia2Hd2dActor *body = &scene->actor[j];
                if (!body->loose && !body->jumps &&
                    body->kind == LUFIA2_HD2D_ACTOR_HERO &&
                    abs(body->x0 + body->x1 - thing->x0 - thing->x1) <= 32 &&
                    thing->y1 >= body->y0 && before < body->foot - 1 &&
                    IsStrokeOf(frame, i, j))
                    before = body->foot - 1;
            }
            thing->foot = (int16_t)before;
            continue;
        }
        if (IsChain(frame, scene, thing)) {
            thing->foot = thing->y1;
            thing->lies = true;
            continue;
        }
        if (thing->foot <= thing->y1 + CARRIED_ABOVE_FEET) {
            for (unsigned j = i + 1; j < scene->actor_count; j++) {
                const Lufia2Hd2dActor *body = &scene->actor[j];
                /* Or over his head: what came out of a chest is a thing of
                 * its own, with its place up there, behind the wall. */
                if (body->loose || body->kind != LUFIA2_HD2D_ACTOR_HERO ||
                    thing->x0 < body->x0 - CARRY_LAG ||
                    thing->x1 > body->x1 + CARRY_LAG ||
                    thing->y1 < body->y0 - CARRY_LAG ||
                    thing->foot > body->foot)
                    continue;
                thing->foot = (int16_t)(body->foot + 1);
                break;
            }
            continue;
        }
        for (unsigned j = 0; j < scene->actor_count; j++) {
            const Lufia2Hd2dActor *body = &scene->actor[j];
            if (body->loose || body->kind == LUFIA2_HD2D_ACTOR_FLOATER ||
                abs(body->x0 + body->x1 - thing->x0 - thing->x1) > 16 ||
                abs(body->foot - thing->foot) > CARRY_LAG ||
                thing->y1 < body->y0 - CARRY_LAG ||
                thing->y1 > (body->y0 + body->y1) / 2)
                continue;
            /* Later in OAM than the body: the game draws it behind them (the
             * Ruby Apple on the floor beyond Maxim's head, map 2A). */
            thing->foot = (int16_t)(body->foot + (j < i ? -1 : 1));
            break;
        }
    }
    return strip_x;
}

static bool Near(const uint8_t *pixel, const uint8_t *colour,
                 int tolerance) {
    return abs(pixel[0] - colour[0]) <= tolerance &&
           abs(pixel[1] - colour[1]) <= tolerance &&
           abs(pixel[2] - colour[2]) <= tolerance;
}

/* Clears an opaque plate or rule pixel and reports that it did. */
static bool Dissolve(uint8_t *pixel, const uint8_t plate[3], int tolerance) {
    static const uint8_t kBlack[3] = {0, 0, 0};
    if (pixel[3] != 255 ||
        !(Near(pixel, plate, tolerance) || Near(pixel, kBlack, tolerance)))
        return false;
    memset(pixel, 0, 4);
    return true;
}

/* The status bar that runs along the bottom while actions play out is one
 * opaque strip: a dark plate, ruled off in black, with a card per party slot
 * set into it. Over the scene only the cards are wanted, so the plate and
 * the rules are dissolved from the strip's edges inwards; each card's own
 * border is a closed ring of a lighter colour and stops the flood.
 *
 * The strip is found by what it is, rows at the bottom of the picture that
 * the interface covers from side to side: the raster state under it differs
 * between the action phase and the victory screen. */
static void CutOutStatusCards(const Lufia2Hd2dScene *scene) {
    static uint32_t stack[SCENE_PIXELS];
    static const uint8_t kBlack[3] = {0, 0, 0};
    const int width = (int)scene->width, height = (int)scene->height;
    /* Its last rule is black, and nothing where the world is black too. */
    int y1 = height;
    while (y1 > height - 4) {
        const uint8_t *row =
            s_interface + (size_t)(y1 - 1) * scene->width * 4;
        unsigned opaque = 0;
        for (int x = 0; x < width; x++)
            opaque += row[x * 4 + 3] == 255;
        if (opaque >= STATUS_BAR_MIN_COLUMNS)
            break;
        y1--;
    }
    int y0 = y1;
    while (y0 > 0) {
        const uint8_t *row =
            s_interface + (size_t)(y0 - 1) * scene->width * 4;
        unsigned opaque = 0;
        for (int x = 0; x < width; x++)
            opaque += row[x * 4 + 3] == 255;
        if (opaque < STATUS_BAR_MIN_COLUMNS)
            break;
        y0--;
    }
    if (y1 - y0 < STATUS_BAR_MIN_ROWS)
        return;

    /* The plate colour is what the strip's second row is made of. */
    uint8_t plate[3] = {0, 0, 0};
    bool found = false;
    for (int x = 0; x < width && !found; x++) {
        const uint8_t *pixel =
            s_interface + ((size_t)(y0 + 1) * scene->width + (size_t)x) * 4;
        if (pixel[3] == 255 && !Near(pixel, kBlack, 2)) {
            memcpy(plate, pixel, 3);
            found = true;
        }
    }
    if (!found)
        return;
    /* A fade pulls every colour together; keep the card borders apart. */
    const int tolerance = 5 + (int)(scene->brightness * 6.0f);

    /* Seeds: the strip's outline, and whatever borders on open ground such
     * as the picture's windowed-off edge columns. A pixel is cleared as it
     * is queued, so it is queued once. */
    size_t count = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = 0; x < width; x++) {
            uint8_t *pixel =
                s_interface + ((size_t)y * scene->width + (size_t)x) * 4;
            const bool open = y == y0 || y == y1 - 1 || x == 0 ||
                              x == width - 1 || !pixel[-1] || !pixel[7];
            if (open && Dissolve(pixel, plate, tolerance))
                stack[count++] = (uint32_t)(y * width + x);
        }
    }
    while (count) {
        const uint32_t at = stack[--count];
        const int x = (int)(at % (uint32_t)width);
        const int y = (int)(at / (uint32_t)width);
        uint8_t *pixel = s_interface + (size_t)at * 4;
        if (x > 0 && Dissolve(pixel - 4, plate, tolerance))
            stack[count++] = at - 1u;
        if (x < width - 1 && Dissolve(pixel + 4, plate, tolerance))
            stack[count++] = at + 1u;
        if (y > y0 && Dissolve(pixel - (size_t)width * 4, plate, tolerance))
            stack[count++] = at - (uint32_t)width;
        if (y < y1 - 1 &&
            Dissolve(pixel + (size_t)width * 4, plate, tolerance))
            stack[count++] = at + (uint32_t)width;
    }
}

/* What a spell lays over the whole picture (fire, a red glow, a blizzard) is
 * light or a veil on top of the scene, and the game has it end where its own
 * picture does: at the sides of the room as drawn, above at the title's rows
 * and below at the status bar. The scene goes on past all four, so there the
 * veil goes on too, mirrored at the edge, which leaves no seam. It must run
 * from side to side: a column of water or a window does not. One that opens
 * as a circle goes on as that circle. */
static bool WashAt(int width, int x, int y) {
    const uint8_t *pixel =
        s_interface + ((size_t)y * (size_t)width + (size_t)x) * 4u;
    return pixel[3] != 255 && (pixel[0] | pixel[1] | pixel[2] | pixel[3]) &&
           !ActorAt(x, y)[3];
}

static void SpreadWash(const Lufia2Hd2dScene *scene, int x0, int x1) {
    enum {
        EDGE = 8,               /* a pattern may leave out its last pixels */
        LEAST_ROWS = 32,
        TITLE_COLUMNS = 128,    /* a row of the title or of the status bar */
        TOP_REACH = 24,         /* how far from the picture's top and bottom */
        BOTTOM_REACH = 80,      /* the veil may end and still be its whole */
        SEARCH = 48,            /* rows past whoever stands before it */
    };
    enum { NONE, SOME, WIDE };
    static float middle = 88.0f;    /* of the circle, while both ends show */
    uint8_t kind[LUFIA2_HD2D_HEIGHT] = {NONE};
    const int width = (int)scene->width, height = (int)scene->height;
    int first = -1, last = -1, top = -1, bottom = -1, rows = 0;
    if (x1 - x0 < 192 || height > LUFIA2_HD2D_HEIGHT)
        return;
    for (int y = 0; y < height; y++) {
        int count = 0, hidden = 0, solid = 0, left = width, right = -1;
        for (int x = x0; x < x1; x++) {
            const bool wash = WashAt(width, x, y);
            const bool actor = ActorAt(x, y)[3] != 0;
            solid += s_interface[((size_t)y * (size_t)width + (size_t)x) * 4u +
                                 3u] == 255 && !actor;
            count += wash;
            hidden += actor;
            if (wash || actor) {
                if (x < left) left = x;
                right = x;
            }
        }
        if (solid > TITLE_COLUMNS || !count)
            continue;
        kind[y] = SOME;
        if (first < 0) first = y;
        last = y;
        if (count * 2 < x1 - x0 - hidden || left > x0 + EDGE ||
            right < x1 - 1 - EDGE)
            continue;
        kind[y] = WIDE;
        rows++;
        if (top < 0) top = y;
        bottom = y;
    }
    if (rows < LEAST_ROWS)
        return;

    /* Past its widest rows it narrows: a circle, that reaches the edge in
     * the first of them. */
    float reach = 1e9f;
    const float across = (float)(x0 + x1) * 0.5f;
    if (top > first + 2 || bottom < last - 2) {
        if (top > first + 2 && bottom < last - 2)
            middle = (float)(top + bottom) * 0.5f;
        const float up = top > first + 2 ? middle - (float)top
                                         : (float)bottom - middle;
        const float half = (float)(x1 - x0) * 0.5f;
        reach = half * half + up * up;
    }
    for (int y = 0; y < height; y++) {
        int row = y;
        if (y < first && first <= TOP_REACH)
            row = 2 * first - 1 - y;
        else if (y > last && last >= height - BOTTOM_REACH)
            row = 2 * last + 1 - y;
        else if (y < first || y > last)
            continue;
        if (row < first) row = first;
        if (row > last) row = last;
        for (int x = 0; x < width; x++) {
            if (row == y && x >= x0 && x < x1)
                continue;
            uint8_t *to =
                s_interface + ((size_t)y * (size_t)width + (size_t)x) * 4u;
            const float dx = (float)x + 0.5f - across;
            const float dy = (float)y - middle;
            if (to[3] == 255 || dx * dx + dy * dy > reach)
                continue;
            int from = x < x0 ? 2 * x0 - 1 - x : x >= x1 ? 2 * x1 - 1 - x : x;
            if (from < x0) from = x0;
            if (from >= x1) from = x1 - 1;
            /* Who stands there hides it: the same column, further on. */
            int at = row;
            for (int step = 1; step <= SEARCH; step++) {
                if (kind[at] == NONE || ActorAt(from, at)[3] ||
                    (reach < 1e9f && kind[at] != WIDE &&
                     !WashAt(width, from, at))) {
                    const int next =
                        row + (step & 1 ? (step + 1) / 2 : -step / 2);
                    if (next >= first && next <= last)
                        at = next;
                } else {
                    break;
                }
            }
            if (WashAt(width, from, at))
                memcpy(to, s_interface +
                       ((size_t)at * (size_t)width + (size_t)from) * 4u, 4);
        }
    }
}

/* ---- field ---------------------------------------------------------- */

enum {
    FIELD_PIXELS = LUFIA2_HD2D_FIELD_MAX_WIDE * 8 *
                   LUFIA2_HD2D_FIELD_MAX_HIGH * 8,
    FIELD_TILES = LUFIA2_HD2D_FIELD_MAX_WIDE * LUFIA2_HD2D_FIELD_MAX_HIGH,
    CHARS = 1024,
    CHAR_WORDS = 16,
    TILE_NUMBER = 0x03ff,
    TILE_PRIORITY = 0x2000,
    TILE_HFLIP = 0x4000,
    TILE_VFLIP = 0x8000,
    /* Tiles a body may reach below its overhang, a house being the tallest
     * thing meant. */
    BODY_TILES = 20,
    /* Tiles below a lintel that it stands in front of: whoever walks under
     * it is that much taller than their feet. */
    HELD_TILES = 3,
    /* An overhang with nothing under it, this many tiles down a column or
     * more, is no upright thing but the top of a wall seen from above. */
    RIM_TILES = 6,
    /* Things side by side are one thing if they stand within this many
     * tiles of each other. */
    JOIN_TILES = 6,
    /* A body this many times taller than wide is no building. */
    THIN_RATIO = 3,
    /* Heights, in picture rows. Whatever blocks the way without being drawn
     * over the sprites is no taller than they are from the knee down, and
     * neither is a parapet seen from above; a room's wall top is where
     * their heads are; a tree is a tree, however many of them the picture
     * stacks up a column; forest stands a little lower than its edge. */
    LOW_HEIGHT = 16,
    RIM_HEIGHT = 16,
    WALL_HEIGHT = 32,
    FIGURE_HEIGHT = 48,
    /* A building is a box two storeys high: its walls rise from where they
     * stand, a row for a row, and what is drawn above that is its roof,
     * lying on top. How deep the roof goes and how high its ridge is the
     * picture does not say, and the game blocks the whole of it alike. */
    BUILDING_HEIGHT = 48,
    CANOPY_HEIGHT = 24,
    FLAT_TOP = 255,              /* base row of a thing of one height */
    RAMP = 254,                  /* base row of a room's wall: see s_ramp */
    /* A room's wall rises a row for each row it lies north of the floor,
     * which is how its face is drawn, and this many for each pixel it lies
     * to the side of the floor or south of it, where it is seen from above
     * and only its foot shows. */
    WALL_SLOPE = 2,
};

static uint8_t s_lower[FIELD_PIXELS * 4];
static uint8_t s_upper[FIELD_PIXELS * 4];
static uint8_t s_far[LUFIA2_HD2D_FAR_WIDE * LUFIA2_HD2D_FAR_HIGH * 64 * 4];
static uint8_t s_veil[FIELD_PIXELS * 4];    /* the sea a cave lies under */
static uint8_t s_water[FIELD_PIXELS * 4];   /* water on its way up or down */
static Lufia2Hd2dTilePatch s_patches[LUFIA2_HD2D_TILE_PATCHES +
                                     LUFIA2_HD2D_FLOOD_PATCHES];
static Lufia2Hd2dTilePatch s_moved[LUFIA2_HD2D_CYCLED_PATCHES];
static uint8_t s_relief[FIELD_PIXELS * 4];
/* Height of a room's walls at each pixel of the window. */
static uint8_t s_ramp[FIELD_PIXELS];
static uint8_t s_floor[FIELD_TILES];

/* A layer's characters, unpacked as they are first asked for. */
typedef struct CharSet {
    uint16_t base;
    uint8_t known[CHARS];        /* 1 read, 2 has picture, 4 one colour,
                                    8 colours counted */
    uint16_t colours[CHARS];     /* bit i: colour i of its row is drawn */
    uint8_t pixels[CHARS][64];
} CharSet;

static CharSet s_chars[2];

/* What the game animates without a word of the map changing -- fire, water,
 * lava -- it animates by copying other characters into VRAM or by turning
 * colours round in a palette row, both by DMA from WRAM (the braziers of
 * the Secret Skills Cave: colours 1 to 5 of row 6, every eleven frames or
 * so; Elcid's canal: colours of row 6 every five frames, its characters
 * every eight). On a map built in 3D the scene's pictures are drawn anew
 * where that happens: here are the characters of both layers and the map's
 * palette rows as the last scene had them, and what of them has changed
 * since. */
static struct {
    bool primed;
    uint8_t map_id;
    uint32_t generation;
    uint16_t base[2];
    uint16_t cgram[128];
    uint16_t chars[2][CHARS * CHAR_WORDS];
    uint8_t changed[2][CHARS / 8];
    uint16_t colours[8];         /* per palette row, the colours changed */
} s_drawn_with;

static const uint8_t *Char(CharSet *set, const uint16_t *vram,
                           unsigned tile) {
    uint8_t *pixels = set->pixels[tile];
    if (set->known[tile])
        return pixels;
    const unsigned at = set->base + tile * CHAR_WORDS;
    uint8_t any = 0, plain = 4;
    for (unsigned row = 0; row < 8u; row++) {
        const uint16_t low = vram[(at + row) & 0x7fffu];
        const uint16_t high = vram[(at + 8u + row) & 0x7fffu];
        for (unsigned x = 0; x < 8u; x++) {
            const unsigned bit = 7u - x;
            const uint8_t index = (uint8_t)(
                ((low >> bit) & 1u) | (((low >> (8u + bit)) & 1u) << 1) |
                (((high >> bit) & 1u) << 2) |
                (((high >> (8u + bit)) & 1u) << 3));
            pixels[row * 8u + x] = index;
            if (index) any = 2;
            if (index != pixels[0]) plain = 0;
        }
    }
    set->known[tile] = (uint8_t)(1u | any | plain);
    return pixels;
}

/* The colours of its palette row a character draws with, 0 (none) left
 * out. */
static uint16_t CharColours(CharSet *set, const uint16_t *vram,
                            unsigned tile) {
    const uint8_t *pixels = Char(set, vram, tile);
    if (!(set->known[tile] & 8u)) {
        unsigned used = 0;
        for (unsigned i = 0; i < 64u; i++)
            used |= 1u << pixels[i];
        set->colours[tile] = (uint16_t)(used & ~1u);
        set->known[tile] |= 8u;
    }
    return set->colours[tile];
}

/* Which characters of the two layers, and which colours of the map's
 * palette rows, are not what the last scene of this map had, and this
 * scene's for the next. False where there is nothing to compare with: the
 * first scene of a map, or of a scene (re)loaded. */
static bool WatchDrawn(const Lufia2Hd2dField *field, const uint16_t *vram,
                       const Lufia2Hd2dTown *built) {
    const bool same = s_drawn_with.primed &&
                      s_drawn_with.map_id == field->map_id &&
                      s_drawn_with.generation == built->generation &&
                      s_drawn_with.base[0] == field->lower_chars &&
                      s_drawn_with.base[1] == field->upper_chars;
    memset(s_drawn_with.changed, 0, sizeof s_drawn_with.changed);
    memset(s_drawn_with.colours, 0, sizeof s_drawn_with.colours);
    for (unsigned i = 0; i < 128u; i++) {
        if (s_drawn_with.cgram[i] == field->cgram[i])
            continue;
        s_drawn_with.colours[i >> 4] |= (uint16_t)(1u << (i & 15u));
        s_drawn_with.cgram[i] = field->cgram[i];
    }
    const unsigned sets = field->upper_chars != field->lower_chars ? 2u : 1u;
    for (unsigned k = 0; k < sets; k++) {
        const unsigned base = k ? field->upper_chars : field->lower_chars;
        for (unsigned tile = 0; tile < CHARS; tile++) {
            const uint16_t *now = vram + ((base + tile * CHAR_WORDS) & 0x7fffu);
            uint16_t *was = s_drawn_with.chars[k] + tile * CHAR_WORDS;
            if (!memcmp(was, now, CHAR_WORDS * sizeof(uint16_t)))
                continue;
            s_drawn_with.changed[k][tile >> 3] |= (uint8_t)(1u << (tile & 7u));
            memcpy(was, now, CHAR_WORDS * sizeof(uint16_t));
        }
    }
    s_drawn_with.primed = true;
    s_drawn_with.map_id = field->map_id;
    s_drawn_with.generation = built->generation;
    s_drawn_with.base[0] = field->lower_chars;
    s_drawn_with.base[1] = field->upper_chars;
    return same;
}

/* What one layer shows in one tile of the window. */
typedef struct TileLook {
    bool drawn;                  /* shows anything at all */
    bool figure;                 /* picture, not a tile of one flat colour */
    bool high;                   /* and drawn over the sprites */
} TileLook;

typedef struct FieldWork {
    const Lufia2Hd2dField *field;
    const uint16_t *vram;
    CharSet *lower_chars, *upper_chars;
    unsigned wide, high;
    bool rooms;
} FieldWork;

static TileLook Look(const FieldWork *work, bool upper, unsigned tx,
                     unsigned ty) {
    const Lufia2Hd2dField *field = work->field;
    const uint16_t entry =
        (upper ? field->upper : field->lower)[(size_t)ty * work->wide + tx];
    CharSet *set = upper ? work->upper_chars : work->lower_chars;
    (void)Char(set, work->vram, entry & TILE_NUMBER);
    const uint8_t known = set->known[entry & TILE_NUMBER];
    /* The lower layer is opaque where it has no picture: the backdrop. */
    TileLook look;
    look.drawn = upper ? (known & 2u) != 0 : true;
    look.figure = !(known & 4u) && look.drawn;
    look.high = look.figure && (entry & TILE_PRIORITY) != 0;
    return look;
}

static uint8_t Facts(const FieldWork *work, unsigned tx, unsigned ty) {
    return work->field->facts[(size_t)ty * work->wide + tx];
}

static bool Blocked(const FieldWork *work, unsigned tx, unsigned ty) {
    return !(Facts(work, tx, ty) & LUFIA2_HD2D_TILE_OPEN);
}

/* In a room the walls are drawn on the upper layer, as beams and posts seen
 * from above and as faces with windows in them, and the same pieces serve
 * wherever a wall runs, over the edge of the floor included. They are the
 * wall, whatever cell they are in. */
static bool UpperWall(const FieldWork *work, unsigned tx, unsigned ty) {
    return work->rooms && (Facts(work, tx, ty) & LUFIA2_HD2D_TILE_WALL) &&
           Look(work, true, tx, ty).drawn;
}

/* A tile as something that may stand on its own: a wall is not. */
static TileLook Thing(const FieldWork *work, bool upper, unsigned tx,
                      unsigned ty) {
    TileLook look = Look(work, upper, tx, ty);
    if (upper && UpperWall(work, tx, ty))
        look.figure = look.high = false;
    return look;
}

/* The window row a body in the lower layer ends on, coming down from an
 * overhang that ends on `from`; `from` itself when nothing there is one. A
 * body is the solid thing the overhang belongs to -- the house under its
 * ridge, the wall under its coping -- so it ends at ground one can walk on,
 * at water, at the void, or at a plain surface. What the upper layer hangs
 * on it, a sign or a shutter, is part of it. */
static unsigned BodyEnd(const FieldWork *work, unsigned tx, unsigned from) {
    for (unsigned ty = from; ty < work->high; ty++) {
        if (ty - from >= BODY_TILES)
            break;
        if (Facts(work, tx, ty) &
            (LUFIA2_HD2D_TILE_OPEN | LUFIA2_HD2D_TILE_HIDDEN |
             LUFIA2_HD2D_TILE_GROUND | LUFIA2_HD2D_TILE_TEXTURE |
             LUFIA2_HD2D_TILE_LIQUID))
            return ty;
    }
    return from;
}

/* How one layer's tile rises: its picture is a face standing on window row
 * `base`, a row of picture to a row of height, and no higher than `cap`.
 * Base zero lies flat; FLAT_TOP is all of one height, `cap`. */
typedef struct Rise {
    uint8_t base, cap;
} Rise;

static Rise s_rise[2][FIELD_TILES];      /* upper, lower */

typedef enum RunKind {
    RUN_LOW,                     /* blocks the way, under the sprites */
    RUN_BODY,                    /* an overhang and the body under it */
    RUN_FIGURE,                  /* an overhang the upper layer holds up */
    RUN_LOOSE,                   /* an overhang with nothing under it */
    RUN_RIM,                     /* the top of a wall, seen from above */
} RunKind;

/* A run of tiles down one column that belongs together. */
typedef struct Run {
    uint16_t tx;
    uint8_t top, over_end, foot;
    uint8_t base;                /* row its face stands on */
    uint8_t kind;
    bool settled;
    uint16_t parent;
} Run;

static Run s_runs[FIELD_TILES / 2];
static uint16_t s_column_runs[LUFIA2_HD2D_FIELD_MAX_WIDE + 2];

static unsigned RunRoot(unsigned i) {
    while (s_runs[i].parent != i) {
        s_runs[i].parent = s_runs[s_runs[i].parent].parent;
        i = s_runs[i].parent;
    }
    return i;
}

/* Rows two runs in neighbouring columns share. */
static int RunOverlap(const Run *a, const Run *b) {
    const int top = a->top > b->top ? a->top : b->top;
    const int foot = a->foot < b->foot ? a->foot : b->foot;
    return foot - top;
}

/* A room's walls. Everything that is not floor is wall, as high as the
 * sprites. Where the floor lies south of it a wall shows its face, and
 * rises a row for each row of the picture, as it was drawn. Elsewhere it is
 * seen from above. What the lower layer draws of it, a cave's ragged edge,
 * slopes up from the floor, so that it leans as a wall does and stays in
 * one piece; the upper layer's beams and posts, and the dark beyond them,
 * are level at the wall's height. */
static void FindWalls(const FieldWork *work) {
    const unsigned wide = work->wide, high = work->high;
    const unsigned pixels_wide = wide * 8u, pixels_high = high * 8u;

    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const uint8_t facts = Facts(work, tx, ty);
            s_floor[(size_t)ty * wide + tx] =
                !(facts & LUFIA2_HD2D_TILE_HIDDEN) &&
                (facts & (LUFIA2_HD2D_TILE_OPEN | LUFIA2_HD2D_TILE_GROUND |
                          LUFIA2_HD2D_TILE_LIQUID)) &&
                !UpperWall(work, tx, ty);
        }

    /* Height of the slope at every pixel: the least, over the floor, of
     * what it costs to come from there. Across, then up and down. */
    for (unsigned y = 0; y < pixels_high; y++) {
        uint8_t *row = s_ramp + (size_t)y * pixels_wide;
        const uint8_t *floor = s_floor + (size_t)(y >> 3) * wide;
        unsigned height = 255;
        for (unsigned x = 0; x < pixels_wide; x++) {
            height = floor[x >> 3] ? 0u : height + WALL_SLOPE;
            if (height > 255u) height = 255u;
            row[x] = (uint8_t)height;
        }
        height = 255;
        for (unsigned x = pixels_wide; x-- > 0;) {
            height = floor[x >> 3] ? 0u : height + WALL_SLOPE;
            if (height > 255u) height = 255u;
            if (height < row[x]) row[x] = (uint8_t)height;
        }
    }
    for (unsigned x = 0; x < pixels_wide; x++) {
        unsigned height = 255;
        for (unsigned y = pixels_high; y-- > 0;) {
            uint8_t *at = s_ramp + (size_t)y * pixels_wide + x;
            height = height + 1u < *at ? height + 1u : *at;
            *at = (uint8_t)height;
        }
        height = 255;
        for (unsigned y = 0; y < pixels_high; y++) {
            uint8_t *at = s_ramp + (size_t)y * pixels_wide + x;
            height = height + WALL_SLOPE < *at ? height + WALL_SLOPE : *at;
            *at = (uint8_t)height;
        }
    }

    /* A beam that runs over the edge of the floor hides the floor under
     * it, and the map draws nothing there. Seen from another place some of
     * it shows, so the floor beside it is carried on beneath. */
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const uint8_t facts = Facts(work, tx, ty);
            if (!UpperWall(work, tx, ty) || Look(work, false, tx, ty).figure ||
                (facts & LUFIA2_HD2D_TILE_HIDDEN) ||
                !(facts & (LUFIA2_HD2D_TILE_OPEN | LUFIA2_HD2D_TILE_GROUND)))
                continue;
            const struct { int x, y; } from[4] = {
                {(int)tx, (int)ty - 1}, {(int)tx - 1, (int)ty},
                {(int)tx + 1, (int)ty}, {(int)tx, (int)ty + 1},
            };
            for (unsigned i = 0; i < 4u; i++) {
                if (from[i].x < 0 || from[i].y < 0 ||
                    from[i].x >= (int)wide || from[i].y >= (int)high)
                    continue;
                /* A floor tile, or one just carried on from above. */
                const bool floor =
                    s_floor[(size_t)from[i].y * wide + (size_t)from[i].x];
                const bool carried =
                    i == 0 && UpperWall(work, tx, ty - 1u) &&
                    !Look(work, false, tx, ty - 1u).figure &&
                    (Facts(work, tx, ty - 1u) &
                     (LUFIA2_HD2D_TILE_OPEN | LUFIA2_HD2D_TILE_GROUND));
                if (!floor && !carried)
                    continue;
                for (unsigned y = 0; y < 8u; y++)
                    memcpy(s_lower + (((size_t)ty * 8u + y) * wide * 8u +
                                      (size_t)tx * 8u) * 4u,
                           s_lower + (((size_t)from[i].y * 8u + y) * wide *
                                          8u + (size_t)from[i].x * 8u) * 4u,
                           8u * 4u);
                break;
            }
        }

    for (unsigned tx = 0; tx < wide; tx++) {
        unsigned base = FLAT_TOP;
        for (unsigned ty = high; ty-- > 0;) {
            const size_t at = (size_t)ty * wide + tx;
            if (s_floor[at]) {
                base = ty;
                continue;
            }
            if (UpperWall(work, tx, ty)) {
                s_rise[0][at].base = (uint8_t)base;
                s_rise[0][at].cap = WALL_HEIGHT;
            }
            /* Under a beam that runs over the floor's edge the floor is
             * floor still. */
            if (Facts(work, tx, ty) &
                    (LUFIA2_HD2D_TILE_OPEN | LUFIA2_HD2D_TILE_GROUND |
                     LUFIA2_HD2D_TILE_LIQUID) &&
                !(Facts(work, tx, ty) & LUFIA2_HD2D_TILE_HIDDEN))
                continue;
            /* A slope carries what is drawn on it. The dark beyond a
             * built room's walls has nothing drawn on it, and is simply
             * as high as the walls. */
            if (!s_rise[1][at].base) {
                s_rise[1][at].base =
                    Look(work, false, tx, ty).figure ? RAMP : FLAT_TOP;
                s_rise[1][at].cap = WALL_HEIGHT;
            }
            /* What else the upper layer lays on a wall lies as the wall
             * does. */
            if (!s_rise[0][at].base && Look(work, true, tx, ty).drawn)
                s_rise[0][at] = s_rise[1][at];
        }
    }
}

/* How high everything on the map is. The picture is drawn the way every map
 * of the game is: a step back on the ground and a step up are both one row
 * of the screen. So each tile is either ground, at no height, or part of
 * something that rises from a row further down the screen; saying which row
 * is saying how tall and how far away each of its pixels is.
 *
 * The game itself tells the important part. It draws over its sprites
 * exactly what someone can walk behind -- a roof's ridge, a tree's crown, a
 * wall's coping -- so every such overhang stands on something further south:
 *
 *  - a body in the lower layer, down to ground one can walk on: a house
 *    under its ridge, a bridge's face under its rail;
 *  - or the rest of the same thing on the upper layer, down to where it
 *    stops blocking the way: a trunk, the posts of a gate;
 *  - or nothing. Then it is part of whatever stands beside it, the rim of a
 *    crown or the eaves of a roof; failing that it stands on its own lower
 *    edge, or, over a way through, hangs as far in front of whoever walks
 *    under it as they are tall. A long one is the top of a wall.
 *
 * Bodies side by side are one building and share its foremost base, so its
 * picture stays whole; so are trunks and posts. What blocks the way but is
 * drawn under the sprites is low: furniture, barrels, crates. And in a room
 * everything outside the floor is wall, as high as the sprites, its face
 * coming down to the floor where the floor lies in front of it. Returns the
 * greatest height, in rows. */
static unsigned FindRelief(const FieldWork *work, bool enclosed) {
    const unsigned wide = work->wide, high = work->high;
    unsigned runs = 0;
    memset(s_rise, 0, sizeof s_rise);
    for (unsigned tx = 0; tx < wide; tx++) {
        s_column_runs[tx] = (uint16_t)runs;
        for (unsigned ty = 0; ty < high;) {
            const unsigned top = ty;
            while (ty < high && (Thing(work, true, tx, ty).high ||
                                 Thing(work, false, tx, ty).high))
                ty++;
            const unsigned over_end = ty;
            while (ty < high && Blocked(work, tx, ty)) {
                const TileLook upper = Thing(work, true, tx, ty);
                if (!upper.figure || upper.high)
                    break;
                ty++;
            }
            if (ty == top) {
                ty++;
                continue;
            }
            if (runs == sizeof s_runs / sizeof s_runs[0])
                break;
            Run *run = &s_runs[runs];
            run->tx = (uint16_t)tx;
            run->top = (uint8_t)top;
            run->over_end = (uint8_t)over_end;
            run->foot = run->base = (uint8_t)ty;
            run->kind = RUN_LOW;
            run->settled = true;
            run->parent = (uint16_t)runs;
            if (over_end > top && ty > over_end) {
                run->kind = RUN_FIGURE;
            } else if (over_end > top) {
                /* In a room what is under a coping is the wall, which rises
                 * with every other wall below. */
                const unsigned end =
                    enclosed ? over_end : BodyEnd(work, tx, over_end);
                if (end > over_end) {
                    run->kind = RUN_BODY;
                    run->foot = run->base = (uint8_t)end;
                } else if (enclosed || over_end - top >= RIM_TILES) {
                    run->kind = RUN_RIM;
                } else {
                    /* Its own lower edge, unless someone can walk through
                     * under it: from its cell to the one south of it, or,
                     * where it ends halfway down a cell, in that cell. */
                    const uint8_t over = Facts(work, tx, over_end - 1u);
                    const bool through =
                        (over & LUFIA2_HD2D_TILE_OPEN) && over_end < high &&
                        !Blocked(work, tx, over_end) &&
                        ((over_end & 1u) ||
                         (over & LUFIA2_HD2D_TILE_THROUGH));
                    run->kind = RUN_LOOSE;
                    run->settled = false;
                    if (through)
                        run->base = (uint8_t)(over_end + HELD_TILES);
                }
            }
            runs++;
            ty = run->foot > top ? run->foot : top + 1u;
        }
    }
    s_column_runs[wide] = s_column_runs[wide + 1u] = (uint16_t)runs;

    /* Bodies that touch side by side and stand about as far south are one
     * building, on its foremost base; trunks and posts likewise. */
    for (unsigned tx = 0; tx + 1u < wide; tx++)
        for (unsigned i = s_column_runs[tx]; i < s_column_runs[tx + 1u]; i++)
            for (unsigned j = s_column_runs[tx + 1u];
                 j < s_column_runs[tx + 2u]; j++) {
                const Run *a = &s_runs[i], *b = &s_runs[j];
                const int apart = (int)a->base - (int)b->base;
                if ((a->kind == RUN_BODY || a->kind == RUN_FIGURE) &&
                    a->kind == b->kind && RunOverlap(a, b) > 0 &&
                    apart <= JOIN_TILES && apart >= -JOIN_TILES)
                    s_runs[RunRoot(j)].parent = (uint16_t)RunRoot(i);
            }
    for (unsigned i = 0; i < runs; i++) {
        Run *root = &s_runs[RunRoot(i)];
        if (s_runs[i].base > root->base)
            root->base = s_runs[i].base;
    }
    /* A building is about as wide as it is tall. A body many times taller
     * than it is wide is a wall running away from the viewer, seen from
     * above: the side of a canal under its corner post. It lies flat, and
     * the post stands for itself. */
    {
        static uint8_t left[FIELD_TILES / 2], right[FIELD_TILES / 2];
        static uint8_t over[FIELD_TILES / 2];
        for (unsigned i = 0; i < runs; i++) {
            left[i] = 255;
            right[i] = 0;
            over[i] = 255;
        }
        for (unsigned i = 0; i < runs; i++) {
            const unsigned root = RunRoot(i);
            const Run *run = &s_runs[i];
            if (run->tx < left[root]) left[root] = (uint8_t)run->tx;
            if (run->tx > right[root]) right[root] = (uint8_t)run->tx;
            if (run->over_end < over[root]) over[root] = run->over_end;
        }
        for (unsigned i = 0; i < runs; i++) {
            const unsigned root = RunRoot(i);
            Run *run = &s_runs[i];
            if (run->kind != RUN_BODY ||
                s_runs[root].base - over[root] <
                    THIN_RATIO * (right[root] - left[root] + 1u))
                continue;
            run->kind = RUN_LOOSE;
            run->settled = false;
            run->foot = run->over_end;
            run->base = run->over_end;
        }
    }
    /* Trunks and posts that touch stand in one row. A building's walls
     * each stand where they stand: a wing set back meets the ground further
     * back, and the roof, level, joins them. */
    for (unsigned i = 0; i < runs; i++)
        if (s_runs[i].kind == RUN_FIGURE)
            s_runs[i].base = s_runs[RunRoot(i)].base;
        else if (s_runs[i].kind == RUN_BODY)
            s_runs[i].base = s_runs[i].foot;

    /* An overhang with nothing under it belongs to what stands beside it,
     * and what belongs to that in turn: outwards from the things that
     * stand, a column at a time. */
    for (unsigned pass = 0; pass < 6u; pass++) {
        bool settled_any = false;
        for (unsigned n = 0; n < runs; n++) {
            const unsigned i = pass & 1u ? runs - 1u - n : n;
            Run *run = &s_runs[i];
            if (run->settled)
                continue;
            const Run *best = NULL;
            int most = 0;
            for (int side = -1; side <= 1; side += 2) {
                const int tx = (int)run->tx + side;
                if (tx < 0 || tx >= (int)wide)
                    continue;
                for (unsigned j = s_column_runs[tx];
                     j < s_column_runs[tx + 1]; j++) {
                    const Run *other = &s_runs[j];
                    const int overlap = RunOverlap(run, other);
                    if (!other->settled || other->kind == RUN_LOW ||
                        other->kind == RUN_RIM || overlap <= most ||
                        other->base < run->over_end)
                        continue;
                    best = other;
                    most = overlap;
                }
            }
            if (best) {
                run->base = best->base;
                run->kind = best->kind;
                run->settled = true;
                settled_any = true;
            }
        }
        if (!settled_any)
            break;
    }

    for (unsigned i = 0; i < runs; i++) {
        const Run *run = &s_runs[i];
        const unsigned tx = run->tx;
        for (unsigned y = run->top; y < run->foot; y++) {
            const size_t at = (size_t)y * wide + tx;
            Rise rise;
            if (run->kind == RUN_LOW ||
                (run->kind == RUN_RIM && y >= run->over_end)) {
                rise.base = run->foot;
                rise.cap = LOW_HEIGHT;
            } else if (run->kind == RUN_RIM) {
                rise.base = FLAT_TOP;
                rise.cap = enclosed ? WALL_HEIGHT : RIM_HEIGHT;
            } else {
                rise.base = run->base;
                rise.cap = run->kind == RUN_FIGURE ? FIGURE_HEIGHT
                                                   : BUILDING_HEIGHT;
            }
            if (Thing(work, true, tx, y).figure)
                s_rise[0][at] = rise;
            /* Under a body's overhang the lower layer shows more of the
             * body, the roof below its ridge; under a tree's, the ground. */
            if (run->kind == RUN_BODY
                    ? y >= run->over_end ||
                      !(Facts(work, tx, y) & (LUFIA2_HD2D_TILE_GROUND |
                                              LUFIA2_HD2D_TILE_LIQUID |
                                              LUFIA2_HD2D_TILE_HIDDEN))
                    : Thing(work, false, tx, y).high)
                s_rise[1][at] = rise;
        }
    }

    if (enclosed) {
        FindWalls(work);
    } else {
        /* What is left of the lower layer and blocks the way is forest. Up
         * each column, it rises from where the open ground in front of it
         * ends. */
        for (unsigned tx = 0; tx < wide; tx++) {
            unsigned base = FLAT_TOP;
            for (unsigned ty = high; ty-- > 0;) {
                const size_t at = (size_t)ty * wide + tx;
                const uint8_t facts = Facts(work, tx, ty);
                if ((facts & (LUFIA2_HD2D_TILE_HIDDEN | LUFIA2_HD2D_TILE_OPEN |
                              LUFIA2_HD2D_TILE_GROUND |
                              LUFIA2_HD2D_TILE_LIQUID)) ||
                    !(facts & LUFIA2_HD2D_TILE_TEXTURE)) {
                    base = ty;
                    continue;
                }
                if (!s_rise[1][at].base) {
                    s_rise[1][at].base = (uint8_t)base;
                    s_rise[1][at].cap = CANOPY_HEIGHT;
                }
                /* What the upper layer lays on it lies at the same height. */
                if (!s_rise[0][at].base && Look(work, true, tx, ty).figure)
                    s_rise[0][at] = s_rise[1][at];
            }
        }
    }

    /* Height of every pixel, and whether what shows there is drawn over the
     * sprites. */
    unsigned tallest = 0;
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const size_t at = (size_t)ty * wide + tx;
            /* The PPU's order: a tile of either layer with its priority set
             * is drawn over the sprites, the lower layer's as well. */
            const bool upper_over =
                (work->field->upper[at] & TILE_PRIORITY) != 0;
            const bool lower_over =
                (work->field->lower[at] & TILE_PRIORITY) != 0;
            for (unsigned y = 0; y < 8u; y++) {
                const unsigned row = ty * 8u + y;
                uint8_t heights[2];
                for (unsigned layer = 0; layer < 2u; layer++) {
                    const Rise rise = s_rise[layer][at];
                    unsigned height = 0;
                    if (rise.base == FLAT_TOP)
                        height = rise.cap;
                    else if (rise.base == RAMP)
                        height = 255;
                    else if (rise.base * 8u > row)
                        height = rise.base * 8u - row;
                    if (height > rise.cap) height = rise.cap;
                    heights[layer] = (uint8_t)height;
                }
                /* What is drawn on a thing is no further back than it. */
                if (heights[0] < heights[1] && s_rise[1][at].base != RAMP)
                    heights[0] = heights[1];
                const bool ramp[2] = {s_rise[0][at].base == RAMP,
                                      s_rise[1][at].base == RAMP};
                uint8_t *out = s_relief + ((size_t)row * wide * 8u +
                                           (size_t)tx * 8u) * 4u;
                const uint8_t *upper = s_upper + ((size_t)row * wide * 8u +
                                                  (size_t)tx * 8u) * 4u;
                const uint8_t *slope = s_ramp + (size_t)row * wide * 8u +
                                       (size_t)tx * 8u;
                for (unsigned x = 0; x < 8u; x++, out += 4, upper += 4) {
                    out[0] = ramp[0] && slope[x] < heights[0] ? slope[x]
                                                              : heights[0];
                    out[1] = ramp[1] && slope[x] < heights[1] ? slope[x]
                                                              : heights[1];
                    out[2] = (upper[3] && upper_over) || lower_over ? 255u
                                                                    : 0u;
                    out[3] = upper[3] ? 255u : 0u;
                    if (out[0] > tallest) tallest = out[0];
                    if (out[1] > tallest) tallest = out[1];
                }
            }
        }
    return tallest;
}

/* ---- a map whose objects have been drawn ----------------------------- */

static uint8_t s_soil[FIELD_PIXELS * 4];
static Lufia2Hd2dCard s_cards[FIELD_TILES * 2];
/* Object each layer's tile of the window stands with, zero for none, and
 * the tile rows from its bottom edge to that object's foot line. */
static uint16_t s_owner[2][FIELD_TILES];     /* lower, upper */
static uint8_t s_stand_rise[2][FIELD_TILES];
static uint8_t s_stand_eave[2][FIELD_TILES];
static uint8_t s_stand_wall[2][FIELD_TILES];
static uint8_t s_stand_flat[2][FIELD_TILES];
static uint16_t s_stand_cap[2][FIELD_TILES][2];
/* Tile rows below the ground of the floor it is on; whether it is that
 * floor and lies; tile rows of wall under it when it stands on another
 * object. */
static uint8_t s_stand_sunk[2][FIELD_TILES];
static uint8_t s_stand_lies[2][FIELD_TILES];
static uint8_t s_stand_perch[2][FIELD_TILES];
static int32_t s_donor[FIELD_TILES];
static uint32_t s_queue[FIELD_TILES];
static Lufia2Hd2dSide s_sides[FIELD_TILES];
/* How many tile rows of roof an object has behind one of its foot lines:
 * how deep the part of a building that stands there is. */
enum { DEPTH_SLOTS = 1024, SIDE_REACH = 32 };
static uint32_t s_depth_key[DEPTH_SLOTS];
static uint8_t s_depth_rows[DEPTH_SLOTS];

/* Window pixel row of the ground under a card's lower edge. */
static int CardGround(const Lufia2Hd2dCard *card) {
    const int rows = (int)card->foot / 8 - (int)card->ty - 1;
    /* On a floor that lies lower a row of picture is that much further
     * north; on a roof it is as much further south as the roof is high. */
    const int perch = card->on_rise < card->on_eave ? card->on_rise
                                                    : card->on_eave;
    return (int)card->foot + (perch - (int)card->sunk) * 8 -
           (rows > card->eave ? (rows - card->eave) * 8 : 0);
}

/* A tile of the window that is the picture of a floor lying lower. */
static bool LiesAt(size_t at) {
    return (s_owner[0][at] && s_stand_lies[0][at]) ||
           (s_owner[1][at] && s_stand_lies[1][at]);
}

/* A layer's tile that stands on a floor lying lower and is below the
 * ground from top to bottom. */
static bool BuriedAt(unsigned layer, size_t at) {
    return s_owner[layer][at] && !s_stand_lies[layer][at] &&
           s_stand_rise[layer][at] + s_stand_perch[layer][at] <
               s_stand_sunk[layer][at];
}

/* A tile of the window where the ground is open: over a floor that lies
 * lower, and before what stands down on it. */
static bool OpenAt(size_t at) {
    return LiesAt(at) || BuriedAt(0, at) || BuriedAt(1, at);
}

/* Such a tile with the floor in it or at the foot of what stands in it. The
 * other kind stands down there with the bank south of it, in a slot as wide
 * as it is high. */
static bool FlooredAt(size_t at, unsigned wide, unsigned high) {
    while (!LiesAt(at)) {
        if (!OpenAt(at) || at / wide + 1u >= high)
            return false;
        at += wide;
    }
    return true;
}

/* North to south, and on one spot the lower layer first. */
static int CardOrder(const void *a, const void *b) {
    const Lufia2Hd2dCard *x = (const Lufia2Hd2dCard *)a;
    const Lufia2Hd2dCard *y = (const Lufia2Hd2dCard *)b;
    const int north_x = CardGround(x), north_y = CardGround(y);
    if (north_x != north_y)
        return north_x < north_y ? -1 : 1;
    return (int)x->upper - (int)y->upper;
}

/* The ground under what stands. The lower layer pictures an object on the
 * very tiles the ground would be on, so taking the object out leaves a gap;
 * it is closed with the nearest ground, taken two tiles at a time so that a
 * pattern of sixteen-pixel blocks runs on unbroken. Seen straight on the gap
 * lies behind the object and none of this shows; it shows where a camera
 * that looks along the ground sees past an edge. */
typedef enum Closing {
    /* Under what stands down on a floor that lies lower, that floor: there
     * the ground is open, and past the foot of a wall one sees the water
     * it stands in. */
    CLOSE_WITH_FLOOR,
    /* Under what stands at the rim of such a floor, the bank it stands on:
     * what is drawn north or south of it along the rim, a quay that the
     * game does not call ground because nobody walks there. */
    CLOSE_ALONG_RIM,
    CLOSE_WITH_GROUND,           /* with what the game calls ground */
    CLOSE_WITH_ANY               /* with whatever does not stand */
} Closing;

/* A tile with a floor that lies lower within a sixteen-pixel block west or
 * east of it. */
static bool RimAt(size_t at, unsigned wide) {
    const int tx = (int)(at % wide);
    for (int beside = -2; beside <= 2; beside++)
        if (beside && tx + beside >= 0 && tx + beside < (int)wide &&
            LiesAt((size_t)((long)at + beside)))
            return true;
    return false;
}

static void CloseGaps(const FieldWork *work, Closing closing) {
    const unsigned wide = work->wide, high = work->high;
    size_t head = 0, tail = 0;
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const size_t at = (size_t)ty * wide + tx;
            const uint8_t facts = Facts(work, tx, ty);
            const bool lies = s_owner[0][at] && s_stand_lies[0][at];
            if (s_donor[at] >= 0 || (facts & LUFIA2_HD2D_TILE_HIDDEN))
                continue;
            if (closing == CLOSE_WITH_FLOOR
                    ? lies
                    : closing == CLOSE_ALONG_RIM
                          ? !s_owner[0][at]
                          : (!s_owner[0][at] || lies) &&
                            (closing == CLOSE_WITH_ANY ||
                             (facts & LUFIA2_HD2D_TILE_GROUND)))
                s_queue[tail++] = (uint32_t)at;
        }
    /* Sources give themselves; they are marked after the scan so that a
     * second pass does not take the first one's answers for sources. */
    const size_t sources = tail;
    while (head < tail) {
        const uint32_t at = s_queue[head];
        const int32_t from = head < sources ? (int32_t)at : s_donor[at];
        head++;
        const int tx = (int)(at % wide), ty = (int)(at / wide);
        static const int kStep[4][2] = {{0, 2}, {-2, 0}, {2, 0}, {0, -2}};
        for (int k = 0; k < 4; k++) {
            const int nx = tx + kStep[k][0], ny = ty + kStep[k][1];
            if (nx < 0 || ny < 0 || nx >= (int)wide || ny >= (int)high)
                continue;
            const size_t next = (size_t)ny * wide + (size_t)nx;
            if (!s_owner[0][next] || s_stand_lies[0][next] ||
                s_donor[next] >= 0)
                continue;
            if (closing == CLOSE_WITH_FLOOR && !BuriedAt(0, next))
                continue;
            if (closing == CLOSE_ALONG_RIM &&
                (kStep[k][0] || !RimAt(next, wide)))
                continue;
            s_donor[next] = from;
            s_queue[tail++] = (uint32_t)next;
        }
    }
}

static uint8_t *DepthSlot(uint16_t object, unsigned foot_row, bool make) {
    const uint32_t key = ((uint32_t)object << 16) | (foot_row & 0xffffu);
    unsigned at = (unsigned)((key * 2654435761u) >> 22);
    for (unsigned tries = 0; tries < DEPTH_SLOTS / 2; tries++) {
        if (s_depth_key[at] == key)
            return &s_depth_rows[at];
        if (!s_depth_key[at]) {
            if (!make)
                return NULL;
            s_depth_key[at] = key;
            s_depth_rows[at] = 0;
            return &s_depth_rows[at];
        }
        at = (at + 1u) & (DEPTH_SLOTS - 1u);
    }
    return NULL;
}

/* The walls that face sideways (Lufia2Hd2dSide). A tile is looked at
 * together with the same height of the same object one column on:
 *  - on the same foot line the wall runs on: no side;
 *  - on a foot line further north the object steps back there, and the side
 *    runs from this tile's line to that one;
 *  - nothing there, and the object ends: the side is as deep as the roof
 *    behind its foot line, with a gable on its top row. What has no roof is
 *    a flat thing, a tree or a fence, and has no side.
 * Only walls are looked at: the roof is one surface (lufia2_hd2d_objects.h)
 * and its edge lies on the gable below it. */
static unsigned StageSides(const FieldWork *work) {
    const unsigned wide = work->wide, high = work->high;
    memset(s_depth_key, 0, sizeof s_depth_key);
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++)
            for (unsigned layer = 0; layer < 2u; layer++) {
                const size_t at = (size_t)ty * wide + tx;
                const unsigned rise = s_stand_rise[layer][at];
                const unsigned eave = s_stand_eave[layer][at];
                if (!s_owner[layer][at] || eave == LUFIA2_HD2D_NO_EAVE ||
                    rise < eave)
                    continue;
                if (s_stand_sunk[layer][at] || s_stand_perch[layer][at])
                    continue;
                uint8_t *rows =
                    DepthSlot(s_owner[layer][at], ty + 1u + rise, true);
                const unsigned deep = rise - eave + 1u;
                if (rows && deep > *rows)
                    *rows = (uint8_t)(deep > 255u ? 255u : deep);
            }

    unsigned sides = 0;
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++)
            for (unsigned layer = 0; layer < 2u; layer++) {
                const size_t at = (size_t)ty * wide + tx;
                const uint16_t object = s_owner[layer][at];
                const unsigned rise = s_stand_rise[layer][at];
                const unsigned eave = s_stand_eave[layer][at];
                const unsigned wall = s_stand_wall[layer][at];
                /* The roof is one surface and has no steps to close. */
                if (!object || rise >= wall)
                    continue;
                /* What stands down in a pit or up on a roof is closed where
                 * it is drawn (DrawStage). */
                if (s_stand_sunk[layer][at] || s_stand_perch[layer][at])
                    continue;
                const int foot_row = (int)(ty + 1u + rise);
                const int from = (int)ty > SIDE_REACH ? (int)ty - SIDE_REACH
                                                      : 0;
                const int to = (int)ty + SIDE_REACH < (int)high
                                   ? (int)ty + SIDE_REACH : (int)high - 1;
                for (int right = 0; right < 2; right++) {
                    const int nx = (int)tx + (right ? 1 : -1);
                    if (nx < 0 || nx >= (int)wide)
                        continue;
                    bool flush = false, nearer = false;
                    int behind = -1;
                    for (int ny = from; ny <= to && !flush; ny++)
                        for (unsigned other = 0; other < 2u; other++) {
                            const size_t next =
                                (size_t)ny * wide + (size_t)nx;
                            if (s_owner[other][next] != object ||
                                s_stand_rise[other][next] != rise)
                                continue;
                            const int theirs = ny + 1 + (int)rise;
                            if (theirs == foot_row)
                                flush = true;
                            else if (theirs > foot_row)
                                nearer = true;
                            else if (theirs > behind)
                                behind = theirs;
                        }
                    if (flush)
                        continue;
                    int back_row = behind;
                    unsigned gable = 0;
                    if (behind < 0) {
                        if (nearer)
                            continue;
                        const uint8_t *rows =
                            DepthSlot(object, (unsigned)foot_row, false);
                        if (!rows || !*rows)
                            continue;
                        back_row = foot_row - (int)*rows;
                        if (rise + 1u == wall)
                            gable = *rows;
                    }
                    if (sides >= sizeof s_sides / sizeof s_sides[0])
                        return sides;
                    Lufia2Hd2dSide *side = &s_sides[sides++];
                    side->tx = (uint16_t)tx;
                    side->ty = (uint16_t)ty;
                    side->foot = (uint16_t)(foot_row * 8);
                    side->back = (int16_t)(back_row * 8);
                    side->eave = (uint8_t)eave;
                    side->flat = s_stand_flat[layer][at];
                    side->cap = s_stand_cap[layer][at][right];
                    side->right = (uint8_t)right;
                    side->upper = (uint8_t)layer;
                    side->gable = (uint8_t)gable;
                }
            }
    return sides;
}

/* Stages a field from the objects drawn for its map: which tiles stand and
 * where, how high every pixel of them is, and the ground without them. */
static unsigned StageObjects(const FieldWork *work,
                             const Lufia2Hd2dObjects *objects,
                             Lufia2Hd2dGround *ground) {
    const Lufia2Hd2dField *field = work->field;
    const unsigned wide = work->wide, high = work->high;
    const size_t pitch = (size_t)wide * 8u;
    /* The window's first tile on the map; the game draws a map again past
     * its edges, and what stands there stands again with it. */
    const int first_x = (field->origin_x + field->map_x) / 8;
    const int first_y = (field->origin_y + field->map_y) / 8;
    const int map_wide = (int)objects->tiles_wide;
    const int map_high = (int)objects->tiles_high;

    unsigned cards = 0;
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const size_t at = (size_t)ty * wide + tx;
            const int mx = ((first_x + (int)tx) % map_wide + map_wide) %
                           map_wide;
            const int my = ((first_y + (int)ty) % map_high + map_high) %
                           map_high;
            const Lufia2Hd2dStand *stand =
                &objects->tiles[(size_t)my * (size_t)map_wide + (size_t)mx];
            const bool shown =
                !(Facts(work, tx, ty) & LUFIA2_HD2D_TILE_HIDDEN);
            const bool drawn = Look(work, true, tx, ty).drawn;
            uint16_t lower = shown ? stand->object[0] : 0;
            uint16_t upper = shown && drawn ? stand->object[1] : 0;
            uint8_t lower_rise = stand->rise[0], upper_rise = stand->rise[1];
            unsigned upper_like = 1;
            /* What the upper layer draws on a thing that stands is part of
             * the picture of that thing, and never further back than it;
             * what it draws on a floor that lies lower lies on that floor,
             * unless it is a thing that stands itself. */
            if (lower && drawn && (!upper || upper_rise < lower_rise)) {
                if (!upper)
                    upper = lower;
                upper_rise = lower_rise;
                upper_like = 0;
            }
            s_owner[0][at] = lower;
            s_owner[1][at] = upper;
            s_stand_rise[0][at] = lower_rise;
            s_stand_rise[1][at] = upper_rise;
            for (unsigned layer = 0; layer < 2u; layer++) {
                const unsigned like = layer ? upper_like : 0u;
                s_stand_eave[layer][at] = stand->eave[like];
                s_stand_wall[layer][at] = stand->wall[like];
                s_stand_flat[layer][at] = stand->flat[like];
                s_stand_cap[layer][at][0] = stand->cap[like][0];
                s_stand_cap[layer][at][1] = stand->cap[like][1];
                s_stand_sunk[layer][at] = stand->sunk[like];
                s_stand_lies[layer][at] = stand->lies[like];
                s_stand_perch[layer][at] =
                    stand->on_rise[like] < stand->on_eave[like]
                        ? stand->on_rise[like] : stand->on_eave[like];
            }
            s_donor[at] = -1;
            for (unsigned layer = 0; layer < 2u; layer++) {
                if (!s_owner[layer][at])
                    continue;
                const unsigned like = layer ? upper_like : 0u;
                const uint16_t entry =
                    (layer ? field->upper : field->lower)[at];
                Lufia2Hd2dCard *card = &s_cards[cards++];
                card->tx = (uint16_t)tx;
                card->ty = (uint16_t)ty;
                card->foot = (uint16_t)(
                    (ty + 1u + s_stand_rise[layer][at]) * 8u);
                card->eave = s_stand_eave[layer][at];
                card->flat = s_stand_flat[layer][at];
                card->cap[0] = s_stand_cap[layer][at][0];
                card->cap[1] = s_stand_cap[layer][at][1];
                card->upper = (uint8_t)layer;
                card->high = (entry & TILE_PRIORITY) != 0;
                card->sunk = s_stand_sunk[layer][at];
                card->lies = s_stand_lies[layer][at];
                card->on_rise = card->lies ? 0u : stand->on_rise[like];
                card->on_eave = stand->on_eave[like];
                card->on_flat = stand->on_flat[like];
                card->on_cap[0] = stand->on_cap[like][0];
                card->on_cap[1] = stand->on_cap[like][1];
                card->edges = 0;
                card->face_ty = 0;
                card->face_rows = 0;
                card->face_upper = 0;
            }
        }
    /* Where the ground is open the map draws the pit's north wall only,
     * and what stands on a roof it draws from the front: there the renderer
     * has sides to fill in, at the tiles where the pit or the thing ends.
     * One card a tile carries them, the lower layer's if it has one. */
    for (unsigned i = 0; i < cards; i++) {
        Lufia2Hd2dCard *card = &s_cards[i];
        const unsigned tx = card->tx, ty = card->ty;
        const size_t at = (size_t)ty * wide + tx;
        const uint16_t object = s_owner[card->upper][at];
        const bool buried = BuriedAt(card->upper, at);
        /* What stands down on a floor that lies lower and has nothing of
         * the pit south of it ends there in mid air: the bank hides its
         * lower edge only from infinitely far. */
        if (buried && ty + 1u < high && !OpenAt(at + wide))
            card->edges |= LUFIA2_HD2D_EDGE_SOUTH;
        const bool pit = card->lies || buried;
        if (!pit && !card->on_rise)
            continue;
        if (card->upper && s_owner[0][at] &&
            (pit ? s_stand_lies[0][at] || BuriedAt(0, at)
                 : s_owner[0][at] == object))
            continue;
        static const int kBeside[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        static const uint8_t kEdge[4] = {
            LUFIA2_HD2D_EDGE_WEST, LUFIA2_HD2D_EDGE_EAST,
            LUFIA2_HD2D_EDGE_NORTH, LUFIA2_HD2D_EDGE_SOUTH};
        for (int k = 0; k < 4; k++) {
            const int nx = (int)tx + kBeside[k][0];
            const int ny = (int)ty + kBeside[k][1];
            const bool inside = nx >= 0 && ny >= 0 && nx < (int)wide &&
                                ny < (int)high;
            const size_t next = inside ? (size_t)ny * wide + (size_t)nx : 0;
            bool ends;
            if (!pit)
                ends = !inside || (s_owner[0][next] != object &&
                                   s_owner[1][next] != object);
            else if (!inside)
                /* Past the window the pit is taken to run on. */
                ends = false;
            else if (k >= 2)
                ends = card->lies && !LiesAt(next);
            else if (card->lies)
                /* Its west and its east wall hang where the floor's
                 * picture ends, also beside a slot: that is no wider than
                 * what stands in it. */
                ends = !FlooredAt(next, wide, high);
            else
                /* Its north wall runs on into such a slot. */
                ends = !OpenAt(next);
            if (ends)
                card->edges |= kEdge[k];
        }
        if (!pit ||
            !(card->edges & (LUFIA2_HD2D_EDGE_WEST | LUFIA2_HD2D_EDGE_EAST)))
            continue;
        /* The north wall of the pit in this column. From a floor: north
         * along it to where it ends, and what stands down on it there. A
         * bridge over the floor does not end it: past a few rows of ground
         * the floor is taken up again. From what stands down there itself:
         * down to its foot. */
        enum { BRIDGE_ROWS = 8 };
        int row = (int)ty;
        if (buried) {
            while (row + 1 < (int)high &&
                   (BuriedAt(0, (size_t)(row + 1) * wide + tx) ||
                    BuriedAt(1, (size_t)(row + 1) * wide + tx)))
                row++;
        } else {
            for (;;) {
                while (row >= 0 && LiesAt((size_t)row * wide + tx))
                    row--;
                if (row < 0 || BuriedAt(0, (size_t)row * wide + tx) ||
                    BuriedAt(1, (size_t)row * wide + tx))
                    break;
                int over = row;
                while (over >= 0 && row - over < BRIDGE_ROWS &&
                       !LiesAt((size_t)over * wide + tx))
                    over--;
                if (over < 0 || !LiesAt((size_t)over * wide + tx))
                    break;
                row = over;
            }
            if (row < 0)
                continue;
        }
        const size_t north = (size_t)row * wide + tx;
        const unsigned layer = BuriedAt(0, north) ? 0u : 1u;
        unsigned rows = 0;
        while (rows < card->sunk && row - (int)rows >= 0 &&
               BuriedAt(layer, (size_t)(row - (int)rows) * wide + tx))
            rows++;
        card->face_ty = (uint16_t)(row + 1);
        card->face_rows = (uint8_t)rows;
        card->face_upper = (uint8_t)layer;
    }
    qsort(s_cards, cards, sizeof s_cards[0], CardOrder);

    /* Heights, and what lies flat but is drawn over the sprites. */
    unsigned tallest = 0;
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const size_t at = (size_t)ty * wide + tx;
            const bool upper_over = !s_owner[1][at] &&
                                    (field->upper[at] & TILE_PRIORITY) != 0;
            const bool lower_over = !s_owner[0][at] &&
                                    (field->lower[at] & TILE_PRIORITY) != 0;
            for (unsigned y = 0; y < 8u; y++) {
                unsigned heights[2];
                for (unsigned layer = 0; layer < 2u; layer++) {
                    /* Above the ground: what lies lower has no height, and
                     * what stands on a roof has that roof's under it. */
                    int height = 0;
                    if (s_owner[layer][at] && !s_stand_lies[layer][at])
                        height = (int)(s_stand_rise[layer][at] * 8u + 8u -
                                       y) +
                                 ((int)s_stand_perch[layer][at] -
                                  (int)s_stand_sunk[layer][at]) * 8;
                    if (height < 0) height = 0;
                    heights[layer] = (unsigned)height;
                    if (heights[layer] > 255u) heights[layer] = 255u;
                    if (heights[layer] > tallest) tallest = heights[layer];
                }
                const size_t pixel = (ty * 8u + y) * pitch + (size_t)tx * 8u;
                uint8_t *out = s_relief + pixel * 4u;
                const uint8_t *upper = s_upper + pixel * 4u;
                for (unsigned x = 0; x < 8u; x++, out += 4, upper += 4) {
                    out[0] = (uint8_t)heights[1];
                    out[1] = (uint8_t)heights[0];
                    out[2] = (upper[3] && upper_over) || lower_over ? 255u
                                                                    : 0u;
                    out[3] = upper[3] && (s_owner[1][at] || !s_owner[0][at])
                                 ? 255u : 0u;
                }
            }
        }

    /* The ground: the lower layer with the gaps closed, and on it what the
     * upper layer lays flat. */
    CloseGaps(work, CLOSE_WITH_FLOOR);
    CloseGaps(work, CLOSE_ALONG_RIM);
    CloseGaps(work, CLOSE_WITH_GROUND);
    CloseGaps(work, CLOSE_WITH_ANY);
    memcpy(s_soil, s_lower, pitch * (size_t)high * 8u * 4u);
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const size_t at = (size_t)ty * wide + tx;
            const bool gap = s_owner[0][at] && s_donor[at] >= 0;
            /* The ground is open over a floor that lies lower and before
             * what stands down on it; the picture left there is what shows
             * where nothing below was drawn. */
            const bool open = OpenAt(at);
            const unsigned from_x = gap ? (unsigned)s_donor[at] % wide : tx;
            const unsigned from_y = gap ? (unsigned)s_donor[at] / wide : ty;
            for (unsigned y = 0; y < 8u; y++) {
                const size_t to = (ty * 8u + y) * pitch + (size_t)tx * 8u;
                if (gap)
                    memcpy(s_soil + to * 4u,
                           s_lower + ((from_y * 8u + y) * pitch +
                                      (size_t)from_x * 8u) * 4u, 8u * 4u);
                if (s_owner[1][at])
                    continue;
                const uint8_t *upper = s_upper + to * 4u;
                uint8_t *out = s_soil + to * 4u;
                for (unsigned x = 0; x < 8u; x++, out += 4, upper += 4)
                    if (upper[3])
                        memcpy(out, upper, 4);
            }
            if (open)
                for (unsigned y = 0; y < 8u; y++) {
                    uint8_t *out = s_soil + ((ty * 8u + y) * pitch +
                                             (size_t)tx * 8u) * 4u;
                    for (unsigned x = 0; x < 8u; x++)
                        out[x * 4u + 3u] = 0;
                }
        }

    ground->soil = s_soil;
    ground->cards = s_cards;
    ground->card_count = cards;
    ground->sides = s_sides;
    ground->side_count = StageSides(work);
    return tallest;
}

static void PutTile(uint8_t *picture, unsigned wide, unsigned tx,
                    unsigned ty, const uint8_t *pixels, uint16_t entry,
                    const uint8_t palette[256][3], const uint8_t *backdrop) {
    const uint8_t (*colours)[3] = palette + ((entry >> 10) & 7u) * 16u;
    for (unsigned y = 0; y < 8u; y++) {
        const unsigned from_y = entry & TILE_VFLIP ? 7u - y : y;
        uint8_t *out = picture + (((size_t)ty * 8u + y) * wide * 8u +
                                  (size_t)tx * 8u) * 4u;
        for (unsigned x = 0; x < 8u; x++, out += 4) {
            const uint8_t index =
                pixels[from_y * 8u + (entry & TILE_HFLIP ? 7u - x : x)];
            const uint8_t *colour = index ? colours[index] : backdrop;
            if (colour) {
                out[0] = colour[0];
                out[1] = colour[1];
                out[2] = colour[2];
                out[3] = 255;
            } else {
                out[0] = out[1] = out[2] = out[3] = 0;
            }
        }
    }
}

/* Whether the game has animated what one layer's tilemap word shows since
 * the last scene (WatchDrawn): its character, or a colour it draws with. */
static bool Animated(const FieldWork *work, uint16_t entry, bool upper) {
    const unsigned tile = entry & TILE_NUMBER;
    const unsigned k = upper && work->upper_chars != work->lower_chars;
    if ((s_drawn_with.changed[k][tile >> 3] >> (tile & 7u)) & 1u)
        return true;
    const uint16_t colours = s_drawn_with.colours[(entry >> 10) & 7u];
    return colours &&
           (CharColours(upper ? work->upper_chars : work->lower_chars,
                        work->vram, tile) & colours) != 0;
}

/* Where the window shows the things a scene built in 3D leaves to be drawn
 * upright (a pillar pushed about), window tiles. */
enum { MAX_UPRIGHTS = 16 };
static struct { uint16_t tx, ty, wide, high; } s_upright[MAX_UPRIGHTS];
static unsigned s_upright_count;

static void FindUprights(const Lufia2Hd2dField *field,
                         const Lufia2Hd2dTown *built) {
    const unsigned wide = field->tiles_wide, high = field->tiles_high;
    s_upright_count = 0;
    if (!built || !built->tile_upper)
        return;
    for (unsigned u = 0; u < built->upright_count; u++) {
        const uint16_t *box = built->uprights + (size_t)u * 4u;
        const uint16_t *words = built->tile_upper +
                                (size_t)box[1] * built->tiles_wide + box[0];
        for (unsigned ty = 0; ty + box[3] <= high; ty++)
            for (unsigned tx = 0; tx + box[2] <= wide; tx++) {
                bool same = true;
                for (unsigned y = 0; same && y < box[3]; y++)
                    for (unsigned x = 0; same && x < box[2]; x++) {
                        const size_t at = (size_t)(ty + y) * wide + tx + x;
                        same = field->upper[at] ==
                                   words[(size_t)y * built->tiles_wide + x] &&
                               !(field->facts[at] & LUFIA2_HD2D_TILE_HIDDEN);
                    }
                bool known = false;
                for (unsigned i = 0; same && i < s_upright_count; i++)
                    known = known || (s_upright[i].tx == tx &&
                                      s_upright[i].ty == ty);
                if (!same || known || s_upright_count == MAX_UPRIGHTS)
                    continue;
                s_upright[s_upright_count].tx = (uint16_t)tx;
                s_upright[s_upright_count].ty = (uint16_t)ty;
                s_upright[s_upright_count].wide = box[2];
                s_upright[s_upright_count].high = box[3];
                s_upright_count++;
            }
    }
}

static bool InUpright(unsigned tx, unsigned ty) {
    for (unsigned i = 0; i < s_upright_count; i++)
        if (tx >= s_upright[i].tx && ty >= s_upright[i].ty &&
            tx < (unsigned)s_upright[i].tx + s_upright[i].wide &&
            ty < (unsigned)s_upright[i].ty + s_upright[i].high)
            return true;
    return false;
}

/* The picture of the pillar last seen standing, and of which map: while it
 * is pushed the game draws it as a sprite, told by this. */
enum { PILLAR_WIDE = 16, PILLAR_HIGH = 32 };
enum { PILLAR_LOOKS = 6 };       /* a statue looks one of four ways */
static struct {
    uint8_t pixel[PILLAR_HIGH][PILLAR_WIDE][4];
    uint8_t kind;
} s_pillar[PILLAR_LOOKS];
static unsigned s_pillar_count;
static int s_pillar_map = -1;

/* Keeps the look of what stands with its corner at a texel of the upper
 * layer, unless it is known; gives back what kind of thing it is. */
static uint8_t KeepPillar(const Lufia2Hd2dField *field, size_t tx, size_t ty) {
    if (s_pillar_map != field->map_id) {
        s_pillar_map = field->map_id;
        s_pillar_count = 0;
    }
    static uint8_t look[PILLAR_HIGH][PILLAR_WIDE][4];
    for (size_t y = 0; y < PILLAR_HIGH; y++)
        memcpy(look[y],
               s_upper + ((ty * 8u + y) * field->tiles_wide * 8u + tx * 8u) *
                             4u,
               sizeof look[y]);
    for (unsigned i = 0; i < s_pillar_count; i++)
        if (!memcmp(look, s_pillar[i].pixel, sizeof look))
            return s_pillar[i].kind;
    /* A pillar's top is flat, corner to corner; a statue's is a head. The
     * pillar with legs, the ground between them, is no round one. */
    const uint8_t kind = !look[0][0][3] && !look[0][PILLAR_WIDE - 1][3] ? 3
                         : look[PILLAR_HIGH - 2][PILLAR_WIDE / 2][3] ? 1 : 2;
    /* Full (a flash gives new looks): the oldest goes. */
    if (s_pillar_count == PILLAR_LOOKS)
        memmove(&s_pillar[0], &s_pillar[1],
                (size_t)--s_pillar_count * sizeof s_pillar[0]);
    memcpy(s_pillar[s_pillar_count].pixel, look, sizeof look);
    s_pillar[s_pillar_count++].kind = kind;
    return kind;
}

static void FindPushedPillar(const Lufia2Hd2dFrame *frame,
                             Lufia2Hd2dScene *scene) {
    if (s_pillar_map != frame->field.map_id || !frame->brightness)
        return;
    for (unsigned i = 0; i < scene->actor_count; i++) {
        Lufia2Hd2dActor *actor = &scene->actor[i];
        const int x0 = (actor->x0 + actor->x1 - PILLAR_WIDE) / 2;
        const int y0 = actor->y1 - PILLAR_HIGH;
        if (actor->pillar || actor->x1 - actor->x0 < PILLAR_WIDE - 2 ||
            actor->x1 - actor->x0 > PILLAR_WIDE ||
            actor->y1 - actor->y0 < PILLAR_HIGH - 2 ||
            actor->y1 - actor->y0 > PILLAR_HIGH)
            continue;
        for (unsigned k = 0; k < s_pillar_count && !actor->pillar; k++) {
            unsigned same = 0, all = 0;
            for (int y = actor->y0; y < actor->y1; y++)
                for (int x = actor->x0; x < actor->x1; x++) {
                    const uint8_t *was = s_pillar[k].pixel[y - y0][x - x0];
                    const uint8_t *is = ActorAt(x + actor->picture_dx,
                                                y + actor->picture_dy);
                    if (!was[3])
                        continue;
                    all++;
                    bool near = is[3] != 0;
                    for (int c = 0; near && c < 3; c++)
                        near = abs(is[c] - was[c] * frame->brightness / 15) <= 24;
                    same += near;
                }
            if (all && same * 5u >= all * 4u)
            actor->pillar = s_pillar[k].kind;
        }
    }
}

/* A slab that lies in the floor and is pushed along it (0C's glass triangle)
 * is a sprite too while it moves: standing up like one it came over the head
 * of who pushed it north (user, 2026-12-30: "Vooral beneden naar boven is
 * lelijk"). It is told by the picture of the map where it was a moment ago,
 * if the scene has those tiles lie flat somewhere. */
enum { SLAB = 16, BY_TILES = 12 };
static struct {
    bool known;
    int map_id, tx, ty;          /* map tile of the corner */
    uint16_t lower[BY_TILES][BY_TILES], upper[BY_TILES][BY_TILES];
    uint8_t pixel[BY_TILES * 8][BY_TILES * 8][3];
} s_by;                          /* round the hero, a picture ago */
static uint8_t s_slab[SLAB][SLAB][3];
static int s_slab_map = -1;

static void KeepBy(const Lufia2Hd2dField *field) {
    const int x0 = (field->origin_x + field->map_x) / 8;
    const int y0 = (field->origin_y + field->map_y) / 8;
    s_by.known = false;
    s_by.map_id = field->map_id;
    s_by.tx = (field->party_x / 16) * 2 - BY_TILES / 2 + 1;
    s_by.ty = (field->party_y / 16) * 2 - BY_TILES / 2 + 1;
    s_by.tx &= ~1;
    s_by.ty &= ~1;
    if (s_by.tx < x0 || s_by.ty < y0 ||
        s_by.tx + BY_TILES > x0 + (int)field->tiles_wide ||
        s_by.ty + BY_TILES > y0 + (int)field->tiles_high)
        return;
    const size_t pitch = (size_t)field->tiles_wide * 8u;
    for (int y = 0; y < BY_TILES; y++)
        for (int x = 0; x < BY_TILES; x++) {
            const size_t at = (size_t)(s_by.ty - y0 + y) * field->tiles_wide +
                              (size_t)(s_by.tx - x0 + x);
            s_by.lower[y][x] = field->lower[at];
            s_by.upper[y][x] = field->upper[at];
        }
    for (int y = 0; y < BY_TILES * 8; y++)
        for (int x = 0; x < BY_TILES * 8; x++) {
            const size_t at = ((size_t)((s_by.ty - y0) * 8 + y) * pitch +
                               (size_t)((s_by.tx - x0) * 8 + x)) * 4u;
            memcpy(s_by.pixel[y][x],
                   s_upper[at + 3u] ? s_upper + at : s_lower + at, 3);
        }
    s_by.known = true;
}

/* Whether the scene has the four tiles at `y`, `x` of what was kept lie flat
 * somewhere. */
static bool LiesFlat(const Lufia2Hd2dTown *town, int y, int x) {
    const bool top = (s_by.upper[y][x] & 0x03ffu) != 0;
    const uint16_t (*was)[BY_TILES] = top ? (const uint16_t (*)[BY_TILES])s_by.upper
                                          : (const uint16_t (*)[BY_TILES])s_by.lower;
    const uint16_t *built = top ? town->tile_upper : town->tile_lower;
    for (size_t ty = 0; ty + 1u < town->tiles_high; ty += 2u)
        for (size_t tx = 0; tx + 1u < town->tiles_wide; tx += 2u) {
            bool same = true;
            for (size_t i = 0; same && i < 4u; i++) {
                const size_t t = (ty + i / 2u) * town->tiles_wide + tx + i % 2u;
                same = built[t] == was[y + (int)(i / 2u)][x + (int)(i % 2u)] &&
                       !(town->tile_drawn[t] & 0x0eu);
            }
            if (same)
                return true;
        }
    return false;
}

static bool LooksLike(const Lufia2Hd2dFrame *frame,
                      const Lufia2Hd2dActor *actor, const uint8_t *was,
                      size_t pitch) {
    const int x0 = (actor->x0 + actor->x1 - SLAB) / 2;
    const int y0 = actor->y1 - SLAB;
    unsigned same = 0, all = 0;
    for (int y = actor->y0; y < actor->y1; y++)
        for (int x = actor->x0; x < actor->x1; x++) {
            const uint8_t *is =
                ActorAt(x + actor->picture_dx, y + actor->picture_dy);
            const uint8_t *old =
                was + (size_t)(y - y0) * pitch + (size_t)(x - x0) * 3u;
            bool near = is[3] != 0;
            all++;
            for (int c = 0; near && c < 3; c++)
                near = abs(is[c] - old[c] * frame->brightness / 15) <= 24;
            same += near;
        }
    return same * 5u >= all * 4u;
}

static void FindPushedSlab(const Lufia2Hd2dFrame *frame,
                           Lufia2Hd2dScene *scene,
                           const Lufia2Hd2dTown *town) {
    const Lufia2Hd2dField *field = &frame->field;
    if (!frame->brightness || !town->tile_drawn || !town->tile_upper)
        return;
    for (unsigned i = 0; i < scene->actor_count; i++) {
        Lufia2Hd2dActor *actor = &scene->actor[i];
        if (!actor->loose || actor->x1 - actor->x0 < SLAB - 1 ||
            actor->x1 - actor->x0 > SLAB || actor->y1 - actor->y0 < SLAB - 1 ||
            actor->y1 - actor->y0 > SLAB)
            continue;
        /* Held over a head it does not lie, whatever it looks like: 0C's
         * raft does lie in the floor, or on the water, until it is taken
         * (user, 2026-12-30: "achter zn hoofd ipv ervoor/op"). One pushed
         * north ends 14 above the feet of who pushes it. */
        if (s_actor_feet[i] > actor->y1 + SLAB - 2)
            continue;
        if (s_slab_map == field->map_id)
            actor->lies = LooksLike(frame, actor, s_slab[0][0], SLAB * 3u);
        if (actor->lies || !s_by.known || s_by.map_id != field->map_id)
            continue;
        const int cx = (field->map_x + (actor->x0 + actor->x1) / 2) / 8;
        const int cy = (field->map_y + actor->y1 - SLAB / 2) / 8;
        for (int y = (cy & ~1) - 2; y <= (cy & ~1) + 2 && !actor->lies; y += 2)
            for (int x = (cx & ~1) - 2; x <= (cx & ~1) + 2; x += 2) {
                const int bx = x - s_by.tx, by = y - s_by.ty;
                if (bx < 0 || by < 0 || bx + 2 > BY_TILES ||
                    by + 2 > BY_TILES ||
                    !LooksLike(frame, actor, s_by.pixel[by * 8][bx * 8],
                               BY_TILES * 8u * 3u) ||
                    !LiesFlat(town, by, bx))
                    continue;
                for (int row = 0; row < SLAB; row++)
                    memcpy(s_slab[row], s_by.pixel[by * 8 + row][bx * 8],
                           sizeof s_slab[row]);
                s_slab_map = field->map_id;
                actor->lies = true;
                break;
            }
    }
}

/* A chest that goes along on a panel (the big one of map C2 has four, one in
 * the inner corner of each quarter): 16 by 16 of something else, with the
 * panel's own plain colour along both its inner sides. */
static uint8_t ChestOnPanel(const Lufia2Hd2dActor *actor) {
    enum { PART = 32, CHEST = 16, ROUND = 2 };
    const int x0 = actor->x0 + actor->picture_dx;
    const int y0 = actor->y0 + actor->picture_dy;
    for (int corner = 0; corner < 4; corner++) {
        const int cx = (corner & 1) * CHEST, cy = (corner >> 1) * CHEST;
        const int px = cx ? CHEST - 1 : CHEST, py = cy ? CHEST - 1 : CHEST;
        const uint8_t *plain = ActorAt(x0 + px, y0 + py);
        bool alone = true;
        int same = 0;
        for (int y = 0; alone && y < PART; y++)
            for (int x = 0; alone && x < PART; x++) {
                const bool in_x = x >= cx && x < cx + CHEST;
                const bool in_y = y >= cy && y < cy + CHEST;
                const bool by_x = cx ? x >= cx - ROUND && x < cx
                                     : x >= CHEST && x < CHEST + ROUND;
                const bool by_y = cy ? y >= cy - ROUND && y < cy
                                     : y >= CHEST && y < CHEST + ROUND;
                const bool is =
                    !memcmp(ActorAt(x0 + x, y0 + y), plain, 3u);
                if (in_x && in_y)
                    same += is;
                else if ((by_x && (in_y || by_y)) || (by_y && in_x))
                    alone = is;
            }
        if (alone && same < CHEST * CHEST / 4)
            return (uint8_t)(1 + corner);
    }
    return 0;
}

/* Every pixel of its box is there: no figure is filled to its corners. */
static bool FilledBody(const Lufia2Hd2dActor *actor, int wide, int high) {
    if (actor->loose || actor->over || actor->kind != LUFIA2_HD2D_ACTOR_HERO ||
        actor->x1 - actor->x0 != wide || actor->y1 - actor->y0 != high)
        return false;
    for (int y = actor->y0; y < actor->y1; y++)
        for (int x = actor->x0; x < actor->x1; x++)
            if (!ActorAt(x + actor->picture_dx, y + actor->picture_dy)[3])
                return false;
    return true;
}

/* Panels that slide over the floor (map C2, the sliding puzzle: 32 by 32,
 * 32 by 64, 64 by 32 and 64 by 64). While one slides the game draws it with
 * sprites, one body of 32 by 32 for each quarter, filled to its corners. No
 * figure is: such a body lies in the floor. So does a bridge of 16 by 64
 * that slides (map 96), two bodies of 16 by 32 one right above the other. */
static void FindSlidingPanel(Lufia2Hd2dScene *scene) {
    enum { PART = 32, NARROW = 16 };
    for (unsigned i = 0; i < scene->actor_count; i++) {
        Lufia2Hd2dActor *actor = &scene->actor[i];
        if (actor->lies)
            continue;
        if (FilledBody(actor, PART, PART)) {
            actor->lies = true;
            actor->chest = ChestOnPanel(actor);
        } else if (FilledBody(actor, NARROW, PART)) {
            for (unsigned j = 0; j < scene->actor_count; j++) {
                Lufia2Hd2dActor *below = &scene->actor[j];
                if (below->x0 == actor->x0 && below->y0 == actor->y1 &&
                    FilledBody(below, NARROW, PART))
                    actor->lies = below->lies = true;
            }
        }
    }
}

/* A floor that gives way (map 66: four slabs of 32 by 32 side by side, with
 * who stands on them) stays where it is in the picture while the camera
 * goes down with it. So how far it has fallen is how far down the map it is
 * since it was first seen. The slabs lie, and all go down together. */
static void FindFallingFloor(const Lufia2Hd2dFrame *frame,
                             Lufia2Hd2dScene *scene) {
    enum { PART = 32, STANDS_OVER = 8 };
    static uint32_t seen;
    static int map_id = -1, from_x, from_row;
    const Lufia2Hd2dField *field = &frame->field;
    for (unsigned i = 0; i < scene->actor_count; i++) {
        const int x = scene->actor[i].x0, y = scene->actor[i].y0;
        unsigned part[4], found = 0;
        for (unsigned j = 0; j < scene->actor_count; j++) {
            const Lufia2Hd2dActor *actor = &scene->actor[j];
            const int dx = actor->x0 - x, dy = actor->y0 - y;
            if (!actor->loose && !actor->over &&
                actor->kind == LUFIA2_HD2D_ACTOR_HERO &&
                actor->x1 - actor->x0 == PART &&
                actor->y1 - actor->y0 == PART && (dx == 0 || dx == PART) &&
                (dy == 0 || dy == PART) && found < 4u)
                part[found++] = j;
        }
        if (found < 4u)
            continue;
        /* With nobody on it, it is a panel that slides (C2), no floor that
         * falls: going south it sank out of sight. */
        bool stood_on = false;
        for (unsigned j = 0; j < scene->actor_count && !stood_on; j++) {
            const Lufia2Hd2dActor *actor = &scene->actor[j];
            const int middle = (actor->x0 + actor->x1) / 2;
            stood_on = j != part[0] && j != part[1] && j != part[2] &&
                       j != part[3] && !actor->loose && !actor->over &&
                       middle >= x && middle < x + 2 * PART &&
                       actor->y1 >= y - STANDS_OVER &&
                       actor->y1 <= y + 2 * PART + STANDS_OVER;
        }
        if (!stood_on)
            continue;
        const int row = field->map_y + y, column = field->map_x + x;
        if (map_id != field->map_id || frame->serial - seen > 8u ||
            abs(column - from_x) > 2 || row < from_row) {
            map_id = field->map_id;
            from_x = column;
            from_row = row;
        }
        seen = frame->serial;
        for (unsigned j = 0; j < scene->actor_count; j++) {
            Lufia2Hd2dActor *actor = &scene->actor[j];
            const int middle = (actor->x0 + actor->x1) / 2;
            const bool slab = j == part[0] || j == part[1] || j == part[2] ||
                              j == part[3];
            if (!slab && (actor->loose || actor->over || middle < x ||
                          middle >= x + 2 * PART ||
                          actor->y1 < y - STANDS_OVER ||
                          actor->y1 > y + 2 * PART + STANDS_OVER))
                continue;
            actor->falls = true;
            actor->fallen = (int16_t)(row - from_row);
            actor->lies = slab;
            /* On their own feet: the slab in front is no body to them. */
            actor->foot = actor->y1;
        }
        return;
    }
}

/* Each of them stands as an actor does, its pixels in the strip below the
 * picture from column `strip_x` on, at the brightness sprites have. */
static void StandUprights(const Lufia2Hd2dFrame *frame,
                          Lufia2Hd2dScene *scene, int strip_x) {
    const Lufia2Hd2dField *field = &frame->field;
    const int strip_y = s_cast.y + s_cast.height;
    for (unsigned i = 0; i < s_upright_count; i++) {
        const int wide = s_upright[i].wide * 8, high = s_upright[i].high * 8;
        if (high > CAST_APART || strip_x + wide > s_cast.x + s_cast.width ||
            scene->actor_count == LUFIA2_HD2D_MAX_ACTORS)
            return;
        const int x0 = field->origin_x + s_upright[i].tx * 8;
        const int y0 = field->origin_y + s_upright[i].ty * 8;
        Box tight = {INT16_MAX, INT16_MAX, INT16_MIN, INT16_MIN};
        for (int y = 0; y < high; y++) {
            const uint8_t *from =
                s_upper + (((size_t)s_upright[i].ty * 8u + (size_t)y) *
                               field->tiles_wide * 8u +
                           (size_t)s_upright[i].tx * 8u) * 4u;
            uint8_t *to = ActorAt(strip_x, strip_y + y);
            for (int x = 0; x < wide; x++, from += 4, to += 4) {
                /* It is of the map: a flash over that takes it along. */
                for (int c = 0; c < 3; c++) {
                    const float at = (float)from[c] * scene->ground.flash[0] +
                                     255.0f * scene->ground.flash[1 + c];
                    to[c] = (uint8_t)((unsigned)fminf(fmaxf(at, 0.0f), 255.0f) *
                                      frame->brightness / 15u);
                }
                to[3] = from[3];
                if (!from[3])
                    continue;
                if (x0 + x < tight.x0) tight.x0 = x0 + x;
                if (x0 + x >= tight.x1) tight.x1 = x0 + x + 1;
                if (y0 + y < tight.y0) tight.y0 = y0 + y;
                if (y0 + y >= tight.y1) tight.y1 = y0 + y + 1;
            }
        }
        if (tight.x1 == INT16_MIN)
            continue;
        const unsigned added = scene->actor_count;
        AddActor(scene, LUFIA2_HD2D_ACTOR_HERO, tight);
        scene->actor[added].picture_dx = (int16_t)(strip_x - x0);
        scene->actor[added].picture_dy = (int16_t)(strip_y - y0);
        if (wide == PILLAR_WIDE && high == PILLAR_HIGH &&
            tight.x1 - tight.x0 == wide && tight.y1 - tight.y0 == high)
            scene->actor[added].pillar =
                KeepPillar(field, s_upright[i].tx, s_upright[i].ty);
        /* A statue's box has room at its side or under it: two of them so
         * near that no more than a head of the farther shows have their
         * boxes to themselves. */
        else if (tight.x0 >= x0 && tight.x1 <= x0 + PILLAR_WIDE &&
                 tight.x1 - tight.x0 >= PILLAR_WIDE - 2 &&
                 tight.y0 <= y0 + 1 && high >= PILLAR_HIGH &&
                 tight.y1 >= y0 + PILLAR_HIGH - 1 &&
                 tight.y1 <= y0 + PILLAR_HIGH)
            scene->actor[added].pillar =
                KeepPillar(field, s_upright[i].tx, s_upright[i].ty);
        else if (wide == PILLAR_WIDE && high == PILLAR_WIDE)
            scene->actor[added].pillar = 4;
        strip_x += wide + 1;
    }
}

/* Whether the game draws the map over its sprites at a pixel of the window:
 * a tile of either layer with its priority set, where it has picture. */
static bool DrawnOver(const Lufia2Hd2dFrame *frame, int wx, int wy) {
    const Lufia2Hd2dField *field = &frame->field;
    const size_t wide = field->tiles_wide;
    const size_t at = (size_t)(wy >> 3) * wide + (size_t)(wx >> 3);
    /* What stands upright hides who is behind it by itself. */
    if (InUpright((unsigned)wx >> 3, (unsigned)wy >> 3))
        return false;
    if ((field->upper[at] & TILE_PRIORITY) &&
        s_upper[((size_t)wy * wide * 8u + (size_t)wx) * 4u + 3u])
        return true;
    const uint16_t entry = field->lower[at];
    if (!(entry & TILE_PRIORITY))
        return false;
    const unsigned x = (unsigned)(wx & 7), y = (unsigned)(wy & 7);
    return Char(&s_chars[0], frame->vram, entry & TILE_NUMBER)
               [(entry & TILE_VFLIP ? 7u - y : y) * 8u +
                (entry & TILE_HFLIP ? 7u - x : x)] != 0;
}

/* A passage out of a cave at the front of a room (the top of the wall over
 * it, level with the upper floor) is drawn over whoever walks in. In a scene
 * built in 3D that top lies flat, and who stands under it would stand on
 * top of it. So of an actor whose feet are under such a tile, what the game
 * draws the map over is left out, as in its own picture. A hole the game
 * opens in the floor (maps 42, 43) has such a tile for its front edge: who
 * goes down in it stands, as far as he shows, at that edge, not up in the
 * air over the feet that are gone. */
static void HideUnder(const Lufia2Hd2dFrame *frame, Lufia2Hd2dScene *scene,
                      const Lufia2Hd2dTown *built) {
    const Lufia2Hd2dField *field = &frame->field;
    const int wide = (int)field->tiles_wide, high = (int)field->tiles_high;
    if (!field->rooms || !built || !built->tile_drawn)
        return;
    const int mx = (field->origin_x + field->map_x) / 8;
    const int my = (field->origin_y + field->map_y) / 8;
    for (unsigned a = 0; a < scene->actor_count; a++) {
        Lufia2Hd2dActor *actor = &scene->actor[a];
        const unsigned group = s_actor_group[a];
        if (actor->falls ||
            (group != NO_GROUP && group < frame->sprite_count &&
             frame->sprites[group].priority >= 3))
            continue;
        const int fx = (actor->x0 + actor->x1) / 2 - field->origin_x;
        const int fy = actor->foot - 1 - field->origin_y;
        if (fx < 0 || fy < 0 || fx >= wide * 8 || fy >= high * 8)
            continue;
        const int tx = mx + (fx >> 3), ty = my + (fy >> 3);
        if (tx < 0 || ty < 0 || tx >= (int)built->tiles_wide ||
            ty >= (int)built->tiles_high)
            continue;
        if (!DrawnOver(frame, fx, fy) ||
            (built->tile_drawn[(size_t)ty * built->tiles_wide + (size_t)tx] &
             0x0eu))
            continue;
        int last = actor->y0;       /* below the last row that shows */
        for (int y = actor->y0; y < actor->y1; y++)
            for (int x = actor->x0; x < actor->x1; x++) {
                const int wx = x - field->origin_x, wy = y - field->origin_y;
                uint8_t *pixel =
                    ActorAt(x + actor->picture_dx, y + actor->picture_dy);
                if (wx >= 0 && wy >= 0 && wx < wide * 8 && wy < high * 8 &&
                    DrawnOver(frame, wx, wy))
                    memset(pixel, 0, 4);
                else if (pixel[3])
                    last = y + 1;
            }
        const size_t at = (size_t)(fy >> 3) * (size_t)wide + (size_t)(fx >> 3);
        const size_t was = (size_t)ty * built->tiles_wide + (size_t)tx;
        if (!actor->loose && last < actor->foot &&
            (field->lower[at] != built->tile_lower[was] ||
             field->upper[at] != built->tile_upper[was]))
            actor->foot = (int16_t)last;
    }
}

/* Who is under a bridge and who on it, at the same place of the map: the game
 * gives the upper layer's tiles priority over whom it is above. Nor does one
 * stand on a bridge that is not there (now, or yet). */
static void FindLow(const Lufia2Hd2dFrame *frame, Lufia2Hd2dScene *scene) {
    const Lufia2Hd2dField *field = &frame->field;
    const int wide = (int)field->tiles_wide, high = (int)field->tiles_high;
    for (unsigned a = 0; a < scene->actor_count; a++) {
        Lufia2Hd2dActor *actor = &scene->actor[a];
        const int fx = (actor->x0 + actor->x1) / 2 - field->origin_x;
        const int fy = actor->foot - 1 - field->origin_y;
        actor->low = false;
        if (fx < 0 || fy < 0 || fx >= wide * 8 || fy >= high * 8)
            continue;
        const unsigned word =
            field->upper[(size_t)(fy >> 3) * (size_t)wide + (size_t)(fx >> 3)];
        actor->low = (word & TILE_PRIORITY) || !(word & TILE_NUMBER);
    }
}

/* A town or a dungeon: the map's two layers in colour, what of them stands,
 * the sprites, and whatever the game writes over the lot. */
static void BuildField(const Lufia2Hd2dFrame *frame, Lufia2Hd2dScene *scene) {
    const Lufia2Hd2dField *field = &frame->field;
    const unsigned width = frame->width, height = frame->height;
    const unsigned wide = field->tiles_wide, high = field->tiles_high;
    const uint32_t *bg3 = frame->layer[LUFIA2_HD2D_BG3];
    const uint32_t *obj = frame->layer[LUFIA2_HD2D_OBJ];

    uint8_t palette[256][3];
    for (unsigned i = 0; i < 256u; i++) {
        const unsigned colour = field->cgram[i];
        palette[i][0] = (uint8_t)((colour & 0x1fu) * 255u / 31u);
        palette[i][1] = (uint8_t)(((colour >> 5) & 0x1fu) * 255u / 31u);
        palette[i][2] = (uint8_t)(((colour >> 10) & 0x1fu) * 255u / 31u);
    }

    FieldWork work = {field, frame->vram, &s_chars[0], &s_chars[0], wide,
                      high, field->rooms};
    s_chars[0].base = field->lower_chars;
    memset(s_chars[0].known, 0, sizeof s_chars[0].known);
    if (field->upper_chars != field->lower_chars) {
        work.upper_chars = &s_chars[1];
        s_chars[1].base = field->upper_chars;
        memset(s_chars[1].known, 0, sizeof s_chars[1].known);
    }
    for (unsigned ty = 0; ty < high; ty++)
        for (unsigned tx = 0; tx < wide; tx++) {
            const size_t at = (size_t)ty * wide + tx;
            PutTile(s_lower, wide, tx, ty,
                    Char(work.lower_chars, frame->vram,
                         field->lower[at] & TILE_NUMBER),
                    field->lower[at], palette, palette[0]);
            PutTile(s_upper, wide, tx, ty,
                    Char(work.upper_chars, frame->vram,
                         field->upper[at] & TILE_NUMBER),
                    field->upper[at], palette, NULL);
            if (field->water)
                PutTile(s_water, wide, tx, ty,
                        Char(work.upper_chars, frame->vram,
                             field->water[at] & TILE_NUMBER),
                        field->water[at], palette, NULL);
            if (field->veil)
                PutTile(s_veil, wide, tx, ty,
                        Char(work.upper_chars, frame->vram,
                             field->veil[at] & TILE_NUMBER),
                        field->veil[at], palette, NULL);
        }
    for (int c = 0; c < 4; c++)
        scene->ground.flash[c] = field->flash[c];
    if (!(field->flash[0] > 0.0f))   /* a recorded frame has none */
        scene->ground.flash[0] = 1.0f;
    scene->ground.water = field->water ? s_water : NULL;
    scene->ground.water_low = field->water_low;
    scene->ground.veil = field->veil ? s_veil : NULL;
    scene->ground.veil_share = field->veil_share;
    scene->ground.sprites_dry = field->sprites_dry;
    scene->ground.open_water = field->open_water;
    scene->ground.far = field->far || field->far_third ? s_far : NULL;
    scene->ground.far_third = field->far_third != NULL;
    scene->ground.far_x = field->far_x;
    scene->ground.far_y = field->far_y;
    /* The third layer's picture, whole; what is left over repeats its edge.
     * The finish dims it, so it is taken back to full brightness first. */
    if (field->far_third && frame->brightness) {
        const uint32_t *third = frame->layer[LUFIA2_HD2D_BG3];
        enum { FAR_X = LUFIA2_HD2D_FAR_WIDE * 8, FAR_Y = LUFIA2_HD2D_FAR_HIGH * 8 };
        /* Past the map's edge a wide picture leaves the layer out. */
        static bool none[FAR_X];
        for (unsigned x = 0; x < FAR_X; x++) {
            const unsigned at = x < frame->width ? x : frame->width - 1u;
            none[x] = true;
            for (unsigned y = 0; none[x] && y < frame->height; y++)
                none[x] = !Alpha(third[y * frame->width + at]);
        }
        for (unsigned y = 0; y < FAR_Y; y++)
            for (unsigned x = 0; x < FAR_X; x++) {
                const size_t at =
                    (size_t)(y < frame->height ? y : frame->height - 1u) *
                        frame->width +
                    (x < frame->width ? x : frame->width - 1u);
                const uint32_t p = third[at];
                const uint8_t *bare =
                    palette[none[x] ? field->far_third[at] >> 1 : 0];
                uint8_t *out = s_far + ((size_t)y * FAR_X + x) * 4u;
                for (int c = 0; c < 3; c++) {
                    const unsigned v = Alpha(p)
                        ? (p >> (16 - 8 * c) & 255u) * 15u / frame->brightness
                        : bare[c];
                    out[c] = (uint8_t)(v > 255u ? 255u : v);
                }
                out[3] = 255;
            }
    }
    for (unsigned at = 0; field->far &&
             at < LUFIA2_HD2D_FAR_WIDE * LUFIA2_HD2D_FAR_HIGH; at++)
        PutTile(s_far, LUFIA2_HD2D_FAR_WIDE, at % LUFIA2_HD2D_FAR_WIDE,
                at / LUFIA2_HD2D_FAR_WIDE,
                Char(work.lower_chars, frame->vram,
                     field->far[at] & TILE_NUMBER),
                field->far[at], palette, palette[0]);

    /* A map built in 3D: the tiles it shows otherwise than the scene was
     * built from (a door that opened), and those the game has animated
     * since the last scene (fire), to be drawn anew into the scene. */
    scene->ground.patches_known = false;
    scene->ground.patches = s_patches;
    scene->ground.patch_count = 0;
    scene->ground.moved = s_moved;
    scene->ground.moved_count = 0;
    {
        const Lufia2Hd2dTown *built = Lufia2Hd2dTownFor(field->map_id);
        FindUprights(field, built);
        if (built && built->tile_lower) {
            const bool watched = WatchDrawn(field, frame->vram, built);
            unsigned turned = 0;
            for (unsigned row = 0; row < 8u; row++)
                turned += s_drawn_with.colours[row] != 0;
            const unsigned most = turned <= LUFIA2_HD2D_CYCLED_ROWS
                                      ? LUFIA2_HD2D_CYCLED_PATCHES
                                      : LUFIA2_HD2D_MOVED_PATCHES;
            const int x0 = (field->origin_x + field->map_x) / 8;
            const int y0 = (field->origin_y + field->map_y) / 8;
            unsigned n = 0, m = 0, flooded = 0;
            bool known = true, over = false;
            for (unsigned ty = 0; known && ty < high; ty++)
                for (unsigned tx = 0; tx < wide; tx++) {
                    const int mx = x0 + (int)tx, my = y0 + (int)ty;
                    if (mx < 0 || my < 0 || mx >= (int)built->tiles_wide ||
                        my >= (int)built->tiles_high)
                        continue;
                    const size_t at = (size_t)ty * wide + tx;
                    if (field->facts[at] & LUFIA2_HD2D_TILE_HIDDEN)
                        continue;
                    const size_t t = (size_t)my * built->tiles_wide + (size_t)mx;
                    const bool as_built =
                        field->lower[at] == built->tile_lower[t] &&
                        field->upper[at] == built->tile_upper[t];
                    const bool animated =
                        watched && (Animated(&work, field->lower[at], false) ||
                                    Animated(&work, field->upper[at], true));
                    if (as_built && !animated)
                        continue;
                    Lufia2Hd2dTilePatch *p;
                    if (!as_built) {
                        const bool flood =
                            flooded < LUFIA2_HD2D_FLOOD_PATCHES &&
                            Lufia2Hd2dTownFloods(built, mx, my);
                        flooded += flood;
                        if (!flood &&
                            n - flooded == LUFIA2_HD2D_TILE_PATCHES) {
                            known = false;
                            break;
                        }
                        p = &s_patches[n++];
                    } else if (m < most) {
                        p = &s_moved[m++];
                    } else {
                        over = true;
                        continue;
                    }
                    p->tile_x = mx;
                    p->tile_y = my;
                    p->lower_word = field->lower[at];
                    p->upper_word = field->upper[at];
                    p->animated = animated;
                    p->stands = false;
                    PutTile(p->lower, 1, 0, 0,
                            Char(work.lower_chars, frame->vram,
                                 field->lower[at] & TILE_NUMBER),
                            field->lower[at], palette, NULL);
                    PutTile(p->upper, 1, 0, 0,
                            Char(work.upper_chars, frame->vram,
                                 field->upper[at] & TILE_NUMBER),
                            field->upper[at], palette, NULL);
                    /* The PPU draws a lower tile with priority over an upper
                     * one without: what a rise of the water leaves under the
                     * rim of a room and the black outside it (map 0A). */
                    if ((field->lower[at] & 0x2000u) &&
                        !(field->upper[at] & 0x2000u))
                        for (unsigned q = 0; q < 64u; q++)
                            if (p->lower[q * 4u + 3u])
                                memset(p->upper + q * 4u, 0, 4);
                    /* It stands: nothing of it on the ground. Nor is it the
                     * wall over a door to who is behind it: on a button (map
                     * 4E) he was gone altogether. */
                    if (InUpright(tx, ty)) {
                        memset(p->upper, 0, sizeof p->upper);
                        p->stands = !as_built;
                    }
                    {
                        uint8_t was[8 * 8 * 4];
                        PutTile(was, 1, 0, 0,
                                Char(work.upper_chars, frame->vram,
                                     built->tile_upper[t] & TILE_NUMBER),
                                built->tile_upper[t], palette, NULL);
                        for (unsigned y = 0; y < 8u; y++) {
                            uint8_t bits = 0;
                            for (unsigned x = 0; x < 8u; x++)
                                if (!was[(y * 8u + x) * 4u + 3u])
                                    bits |= (uint8_t)(1u << x);
                            p->bare[y] = bits;
                        }
                    }
                }
            /* Many at once: only when they were there a picture ago too. */
            static uint32_t many_serial;
            static uint8_t many_map;
            if (known && n - flooded > LUFIA2_HD2D_FEW_PATCHES) {
                known = many_map == field->map_id &&
                        many_serial + 1u == frame->serial;
                many_map = field->map_id;
                many_serial = frame->serial;
            }
            scene->ground.patches_known = known;
            scene->ground.patch_count = known ? n : 0;
            scene->ground.moved_count = known && !over ? m : 0;
        }
    }

    scene->ground.lower = s_lower;
    scene->ground.upper = s_upper;
    scene->ground.relief = s_relief;
    scene->ground.tiles_wide = wide;
    scene->ground.tiles_high = high;
    scene->ground.origin_x = field->origin_x;
    scene->ground.origin_y = field->origin_y;
    scene->ground.map_x = field->map_x;
    scene->ground.map_y = field->map_y;
    scene->ground.map_id = field->map_id;
    memcpy(scene->ground.backdrop, palette[0], 3);
    scene->ground.enclosed = field->rooms;
    scene->ground.party_x = field->party_x;
    scene->ground.party_y = field->party_y;
    scene->ground.hidden = field->hidden;
    scene->ground.cells_wide = field->cells_wide;
    scene->ground.cells_high = field->cells_high;
    /* A map whose objects have been drawn stands as drawn; any other is read
     * from the game's layering and stays in the game's own view. */
    const Lufia2Hd2dObjects *objects = Lufia2Hd2dObjectsFor(field->map_id);
    scene->ground.tallest = objects
        ? StageObjects(&work, objects, &scene->ground)
        : FindRelief(&work, field->rooms);

    /* The sprites stand on the map. They are drawn here and not taken from
     * the PPU's picture, which ends where its screen does; in a town built
     * in 3D, or the rooms of one, as far as its camera sees, with the strip
     * below for DrawApart. */
    const bool town = Lufia2Hd2dTownFor(field->map_id) != NULL;
    if (town) {
        SetCast(scene, -TOWN_CAST_BESIDE, -TOWN_CAST_ABOVE,
                (int)width + 2 * TOWN_CAST_BESIDE,
                (int)height + TOWN_CAST_ABOVE + TOWN_CAST_BELOW);
        scene->actors_height += CAST_APART;
    } else {
        SetCast(scene, -CAST_BESIDE, -CAST_ABOVE,
                (int)width + 2 * CAST_BESIDE, (int)height + CAST_ABOVE);
    }
    memset(s_actors, 0,
           (size_t)scene->actors_width * scene->actors_height * 4u);
    DrawSprites(frame);
    /* A town built in 3D throws the characters' shadows itself: the ones
     * drawn under their feet go, before the sprites are boxed, so that a
     * box ends at the feet. */
    if (town)
        Lufia2Hd2dShadowStrip(frame, frame->sprite_keeps_shadow, s_actors,
                              (size_t)s_cast.width, s_cast.x, s_cast.y,
                              s_cast.width, s_cast.height);

    /* Of the picture itself the third layer is written over the map:
     * windows, text, the name of the place. Where the game blends that layer
     * in, the blend is measured against what the layers below it show,
     * sprites under the tiles drawn over them. */
    const unsigned level = frame->brightness;
    for (unsigned y = 0; y < height; y++) {
        const Lufia2Hd2dLine *line = &frame->lines[y];
        const int wy = (int)y - field->origin_y;
        for (unsigned x = 0; x < width; x++) {
            const size_t i = (size_t)y * width + x;
            const int wx = (int)x - field->origin_x;
            memset(s_interface + i * 4, 0, 4);
            if (wx < 0 || wy < 0 || wx >= (int)(wide * 8u) ||
                wy >= (int)(high * 8u))
                continue;
            const size_t tile = (size_t)(wy >> 3) * wide + (size_t)(wx >> 3);
            if (!Alpha(bg3[i]) ||
                (field->far_third && !(field->far_third[i] & 1u)))
                continue;
            const size_t at = ((size_t)wy * wide * 8u + (size_t)wx) * 4u;
            const uint8_t *lower = s_lower + at, *upper = s_upper + at;
            const bool upper_high = upper[3] &&
                                    (field->upper[tile] & TILE_PRIORITY);
            const bool lower_high = (field->lower[tile] & TILE_PRIORITY) != 0;
            uint8_t world[3];
            if (!upper_high && !lower_high && Alpha(obj[i])) {
                world[0] = (uint8_t)(obj[i] >> 16);
                world[1] = (uint8_t)(obj[i] >> 8);
                world[2] = (uint8_t)obj[i];
            } else {
                const uint8_t *top = upper[3] && (upper_high || !lower_high)
                                         ? upper : lower;
                for (int c = 0; c < 3; c++)
                    world[c] = (uint8_t)(top[c] * level / 15u);
            }
            SolveInterface(world, frame->flat[i], bg3[i], line,
                           s_interface + i * 4);
        }
    }
    scene->background_x1 = width;
    scene->background_cover = 1.0f;
    BuildActors(frame, scene);
    if (town) {
        const int free_x = DrawApart(frame, scene);
        StandUprights(frame, scene, free_x);
        FindPushedPillar(frame, scene);
        FindPushedSlab(frame, scene, Lufia2Hd2dTownFor(field->map_id));
        FindSlidingPanel(scene);
        FindFallingFloor(frame, scene);
        KeepBy(field);
        FindLow(frame, scene);
        HideUnder(frame, scene, Lufia2Hd2dTownFor(field->map_id));
    }
}

void Lufia2Hd2dBuildScene(const Lufia2Hd2dFrame *frame,
                         Lufia2Hd2dScene *scene) {
    const unsigned width = frame->width, height = frame->height;
    memset(scene, 0, sizeof *scene);
    scene->kind = frame->kind;
    scene->plane = frame->plane;
    scene->background = s_background;
    scene->actors = s_actors;
    scene->interface = s_interface;
    scene->width = width;
    scene->height = height;
    scene->native_x = frame->native_x;
    scene->background_id = frame->background_id;
    scene->brightness = (float)frame->brightness / 15.0f;
    scene->serial = frame->serial;
    scene->wave = frame->waved ? frame->wave : NULL;

    const uint32_t *bg1 = frame->layer[LUFIA2_HD2D_BG1];
    const uint32_t *bg2 = frame->layer[LUFIA2_HD2D_BG2];
    const uint32_t *bg3 = frame->layer[LUFIA2_HD2D_BG3];
    const uint32_t *obj = frame->layer[LUFIA2_HD2D_OBJ];
    unsigned x0 = width, x1 = 0;
    size_t covered = 0;
    SetCast(scene, 0, 0, (int)width, (int)height);

    /* The world map's ground is the plane itself, drawn by the renderer;
     * of the picture only the sprites are taken, and they all stand on it.
     * Nothing else is laid over the scene. */
    if (frame->kind == LUFIA2_HD2D_MAP) {
        memset(s_background, 0, (size_t)width * height * 4);
        BuildField(frame, scene);
        return;
    }
    if (frame->kind == LUFIA2_HD2D_WORLD_MAP) {
        const size_t pixels = (size_t)width * height;
        memset(s_background, 0, pixels * 4);
        memset(s_interface, 0, pixels * 4);
        for (size_t i = 0; i < pixels; i++)
            PutRgba(s_actors + i * 4, Alpha(obj[i]) ? obj[i] : 0u);
        scene->background_x1 = width;
        scene->background_cover = 1.0f;
        BuildActors(frame, scene);
        return;
    }

    for (unsigned y = 0; y < height; y++) {
        const Lufia2Hd2dLine *line = &frame->lines[y];
        for (unsigned x = 0; x < width; x++) {
            const size_t i = (size_t)y * width + x;
            uint32_t world = frame->backdrop;

            const uint32_t back = Alpha(bg1[i]) ? bg1[i] : 0u;
            PutRgba(s_background + i * 4, back);
            if (back) {
                world = back;
                covered++;
                if (x < x0) x0 = x;
                if (x >= x1) x1 = x + 1;
            }

            /* BG3 lies over BG2 wherever both belong to the interface. */
            uint32_t actor = 0, plain = Alpha(bg3[i]) ? bg3[i] : 0u;
            if (Alpha(bg2[i])) {
                if (Bg2IsWorld(frame, (int)x - (int)frame->native_x, (int)y))
                    actor = bg2[i];
                else if (!plain)
                    plain = bg2[i];
            }
            if (Alpha(obj[i]))
                actor = obj[i];
            PutRgba(s_actors + i * 4, actor);
            if (actor)
                world = actor;

            uint8_t *rgb = s_world + i * 3;
            rgb[0] = (uint8_t)(world >> 16);
            rgb[1] = (uint8_t)(world >> 8);
            rgb[2] = (uint8_t)world;
            SolveInterface(rgb, frame->flat[i], plain, line,
                           s_interface + i * 4);
            /* The status bar's black (its rules, the bars' insides) before a
             * room that has gone black for a spell: the bar's all the same,
             * or it is not known for one strip. */
            if (y + STATUS_BAR_ROWS >= height && Alpha(plain) &&
                SameColour(frame->flat[i], plain))
                PutRgba(s_interface + i * 4,
                        frame->flat[i] | 0xff000000u);
        }
    }
    if (x1 <= x0) {
        x0 = 0;
        x1 = width;
    }
    /* Beside the room as drawn the game's picture is black, over sprites
     * too: no black over them where the scene goes on (a bolt of Dark
     * aura's, 84). */
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++) {
            const size_t i = (size_t)y * width + x;
            if ((x < x0 || x >= x1) && Alpha(obj[i]) && !Alpha(bg2[i]) &&
                !Alpha(bg3[i]) && !(frame->flat[i] & 0xffffffu))
                PutRgba(s_interface + i * 4, 0u);
        }
    scene->background_x0 = x0;
    scene->background_x1 = x1;
    scene->background_cover =
        (float)covered / (float)((size_t)(x1 - x0) * height);

    CutOutStatusCards(scene);
    SpreadWash(scene, (int)x0, (int)x1);
    BuildActors(frame, scene);
}

/* ---- recording ------------------------------------------------------ */

/* A frame with a field is version 3 with a field block appended, and has a
 * version of its own; frames without one are still written as version 3.
 * A field of rooms is followed by the map's hidden cells: two words, its
 * width and height in cells, and a byte a cell. A reader that does not know
 * of them stops before; a file without them has no rooms hidden. */
enum {
    RECORD_MAGIC = 0x4448324c /* "L2HD" */,
    RECORD_VERSION = 10,
    RECORD_VERSION_FIELD = 11,
};

typedef struct RecordField {
    uint32_t tiles_wide, tiles_high;
    int32_t origin_x, origin_y;
    int32_t map_x, map_y;
    uint16_t lower_chars, upper_chars;
    uint32_t map_id, rooms;
} RecordField;

typedef struct RecordHeader {
    uint32_t magic, version;
    uint32_t width, height, native_x, serial;
    uint32_t backdrop;
    uint32_t enemy_count, sprite_count;
    /* The third: 1 enemies on BG2, 2 the battle is opening. */
    uint8_t background_id, brightness, enemies_on_bg2, kind;
    /* Zero by zero when the frame has no plane, or no terrain. */
    uint32_t tiles_wide, tiles_high;
    uint32_t terrain_wide, terrain_high;
    float origin_x, origin_y;
} RecordHeader;

bool Lufia2Hd2dSaveFrame(const char *path, const Lufia2Hd2dFrame *frame) {
    if (!path || !frame || !frame->flat)
        return false;
    FILE *file = fopen(path, "wb");
    if (!file)
        return false;
    const bool has_field = frame->kind == LUFIA2_HD2D_MAP &&
                           frame->field.lower != NULL;
    const RecordHeader header = {
        RECORD_MAGIC, has_field ? RECORD_VERSION_FIELD : RECORD_VERSION,
        frame->width, frame->height,
        frame->native_x, frame->serial, frame->backdrop,
        frame->enemy_count, frame->sprite_count, frame->background_id,
        frame->brightness,
        (uint8_t)((frame->enemies_on_bg2 ? 1u : 0u) |
                  (frame->battle_opening ? 2u : 0u)),
        (uint8_t)frame->kind,
        frame->plane.tiles ? frame->plane.tiles_wide : 0u,
        frame->plane.tiles ? frame->plane.tiles_high : 0u,
        frame->plane.terrain ? frame->plane.terrain_wide : 0u,
        frame->plane.terrain ? frame->plane.terrain_high : 0u,
        frame->plane.origin_x, frame->plane.origin_y,
    };
    const size_t picture = (size_t)frame->width * frame->height * 4u;
    const size_t cells = (size_t)header.tiles_wide * header.tiles_high;
    const size_t blocks = (size_t)header.terrain_wide * header.terrain_high;
    bool ok = frame->vram &&
              fwrite(&header, sizeof header, 1, file) == 1 &&
              fwrite(frame->lines, sizeof frame->lines, 1, file) == 1 &&
              fwrite(frame->enemies, sizeof frame->enemies, 1, file) == 1 &&
              fwrite(frame->sprites, sizeof frame->sprites, 1, file) == 1 &&
              fwrite(frame->vram, sizeof(uint16_t), LUFIA2_HD2D_VRAM_WORDS,
                     file) == LUFIA2_HD2D_VRAM_WORDS &&
              fwrite(frame->sprite_chars, sizeof frame->sprite_chars, 1,
                     file) == 1 &&
              fwrite(frame->sprite_cgram, sizeof frame->sprite_cgram, 1,
                     file) == 1;
    for (unsigned i = 0; ok && i < LUFIA2_HD2D_LAYERS; i++)
        ok = fwrite(frame->layer[i], 1, picture, file) == picture;
    ok = ok && fwrite(frame->flat, 1, picture, file) == picture;
    if (ok && cells)
        ok = fwrite(frame->plane.tiles, 1, cells, file) == cells &&
             fwrite(frame->plane.chars, 1, LUFIA2_HD2D_PLANE_CHAR_BYTES,
                    file) == LUFIA2_HD2D_PLANE_CHAR_BYTES &&
             fwrite(frame->plane.cgram, sizeof frame->plane.cgram, 1,
                    file) == 1;
    if (ok && blocks)
        ok = fwrite(frame->plane.terrain, 1, blocks, file) == blocks;
    if (ok && has_field) {
        const Lufia2Hd2dField *field = &frame->field;
        const RecordField block = {
            field->tiles_wide, field->tiles_high, field->origin_x,
            field->origin_y, field->map_x, field->map_y,
            field->lower_chars, field->upper_chars, field->map_id,
            field->rooms ? 1u : 0u,
        };
        const size_t tiles = (size_t)field->tiles_wide * field->tiles_high;
        ok = fwrite(&block, sizeof block, 1, file) == 1 &&
             fwrite(field->lower, sizeof(uint16_t), tiles, file) == tiles &&
             fwrite(field->upper, sizeof(uint16_t), tiles, file) == tiles &&
             fwrite(field->facts, 1, tiles, file) == tiles &&
             fwrite(field->cgram, sizeof field->cgram, 1, file) == 1;
        if (ok && field->hidden) {
            const uint32_t size[2] = {field->cells_wide, field->cells_high};
            const size_t cells = (size_t)size[0] * size[1];
            ok = fwrite(size, sizeof size, 1, file) == 1 &&
                 fwrite(field->hidden, 1, cells, file) == cells;
        }
    }
    return fclose(file) == 0 && ok;
}

void Lufia2Hd2dFreeFrame(Lufia2Hd2dFrame *frame) {
    if (!frame)
        return;
    for (unsigned i = 0; i < LUFIA2_HD2D_LAYERS; i++)
        free((void *)frame->layer[i]);
    free((void *)frame->flat);
    free((void *)frame->plane.tiles);
    free((void *)frame->plane.chars);
    free((void *)frame->plane.terrain);
    free((void *)frame->field.lower);
    free((void *)frame->field.upper);
    free((void *)frame->field.facts);
    free((void *)frame->field.hidden);
    free((void *)frame->vram);
    memset(frame, 0, sizeof *frame);
}

bool Lufia2Hd2dLoadFrame(const char *path, Lufia2Hd2dFrame *frame) {
    if (!path || !frame)
        return false;
    memset(frame, 0, sizeof *frame);
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    RecordHeader header;
    bool ok = fread(&header, sizeof header, 1, file) == 1 &&
              header.magic == RECORD_MAGIC &&
              (header.version == RECORD_VERSION ||
               header.version == RECORD_VERSION_FIELD) &&
              header.width >= LUFIA2_HD2D_NATIVE_WIDTH &&
              header.width <= LUFIA2_HD2D_MAX_WIDTH &&
              header.height == LUFIA2_HD2D_HEIGHT &&
              header.enemy_count <= LUFIA2_HD2D_ENEMIES &&
              header.sprite_count <= LUFIA2_HD2D_OAM_SLOTS &&
              header.kind < LUFIA2_HD2D_KINDS &&
              header.tiles_wide <= 1024u && header.tiles_high <= 1024u &&
              header.terrain_wide <= 512u && header.terrain_high <= 512u;
    ok = ok && fread(frame->lines, sizeof frame->lines, 1, file) == 1 &&
         fread(frame->enemies, sizeof frame->enemies, 1, file) == 1 &&
         fread(frame->sprites, sizeof frame->sprites, 1, file) == 1;
    if (ok) {
        uint16_t *vram = (uint16_t *)malloc(
            LUFIA2_HD2D_VRAM_WORDS * sizeof(uint16_t));
        frame->vram = vram;
        ok = vram &&
             fread(vram, sizeof(uint16_t), LUFIA2_HD2D_VRAM_WORDS, file) ==
                 LUFIA2_HD2D_VRAM_WORDS &&
             fread(frame->sprite_chars, sizeof frame->sprite_chars, 1,
                   file) == 1 &&
             fread(frame->sprite_cgram, sizeof frame->sprite_cgram, 1,
                   file) == 1;
    }
    if (ok) {
        frame->width = header.width;
        frame->height = header.height;
        frame->native_x = header.native_x;
        frame->serial = header.serial;
        frame->backdrop = header.backdrop;
        frame->enemy_count = header.enemy_count;
        frame->sprite_count = header.sprite_count;
        frame->background_id = header.background_id;
        frame->brightness = header.brightness;
        frame->enemies_on_bg2 = (header.enemies_on_bg2 & 1u) != 0;
        frame->battle_opening = (header.enemies_on_bg2 & 2u) != 0;
        frame->kind = (Lufia2Hd2dKind)header.kind;
    }
    const size_t picture = (size_t)header.width * header.height * 4u;
    for (unsigned i = 0; ok && i <= LUFIA2_HD2D_LAYERS; i++) {
        uint32_t *pixels = (uint32_t *)malloc(picture);
        ok = pixels && fread(pixels, 1, picture, file) == picture;
        if (i < LUFIA2_HD2D_LAYERS) frame->layer[i] = pixels;
        else frame->flat = pixels;
    }
    const size_t cells = (size_t)header.tiles_wide * header.tiles_high;
    if (ok && cells) {
        uint8_t *tiles = (uint8_t *)malloc(cells);
        uint8_t *chars = (uint8_t *)malloc(LUFIA2_HD2D_PLANE_CHAR_BYTES);
        frame->plane.tiles = tiles;
        frame->plane.chars = chars;
        frame->plane.tiles_wide = header.tiles_wide;
        frame->plane.tiles_high = header.tiles_high;
        frame->plane.origin_x = header.origin_x;
        frame->plane.origin_y = header.origin_y;
        ok = tiles && chars && fread(tiles, 1, cells, file) == cells &&
             fread(chars, 1, LUFIA2_HD2D_PLANE_CHAR_BYTES, file) ==
                 LUFIA2_HD2D_PLANE_CHAR_BYTES &&
             fread(frame->plane.cgram, sizeof frame->plane.cgram, 1,
                   file) == 1;
    }
    const size_t blocks = (size_t)header.terrain_wide * header.terrain_high;
    if (ok && cells && blocks) {
        uint8_t *terrain = (uint8_t *)malloc(blocks);
        frame->plane.terrain = terrain;
        frame->plane.terrain_wide = header.terrain_wide;
        frame->plane.terrain_high = header.terrain_high;
        ok = terrain && fread(terrain, 1, blocks, file) == blocks;
    }
    if (ok && header.version == RECORD_VERSION_FIELD) {
        Lufia2Hd2dField *field = &frame->field;
        RecordField block;
        ok = fread(&block, sizeof block, 1, file) == 1 &&
             block.tiles_wide && block.tiles_high &&
             block.tiles_wide <= LUFIA2_HD2D_FIELD_MAX_WIDE &&
             block.tiles_high <= LUFIA2_HD2D_FIELD_MAX_HIGH;
        if (ok) {
            const size_t tiles = (size_t)block.tiles_wide * block.tiles_high;
            uint16_t *lower = (uint16_t *)malloc(tiles * sizeof(uint16_t));
            uint16_t *upper = (uint16_t *)malloc(tiles * sizeof(uint16_t));
            uint8_t *facts = (uint8_t *)malloc(tiles);
            field->lower = lower;
            field->upper = upper;
            field->facts = facts;
            field->tiles_wide = block.tiles_wide;
            field->tiles_high = block.tiles_high;
            field->origin_x = block.origin_x;
            field->origin_y = block.origin_y;
            field->map_x = block.map_x;
            field->map_y = block.map_y;
            field->lower_chars = block.lower_chars;
            field->upper_chars = block.upper_chars;
            field->map_id = (uint8_t)block.map_id;
            field->rooms = block.rooms != 0;
            ok = lower && upper && facts &&
                 fread(lower, sizeof(uint16_t), tiles, file) == tiles &&
                 fread(upper, sizeof(uint16_t), tiles, file) == tiles &&
                 fread(facts, 1, tiles, file) == tiles &&
                 fread(field->cgram, sizeof field->cgram, 1, file) == 1;
        }
        uint32_t size[2];
        if (ok && field->rooms && fread(size, sizeof size, 1, file) == 1 &&
            size[0] && size[1] && size[0] <= 256u && size[1] <= 256u) {
            const size_t cells = (size_t)size[0] * size[1];
            uint8_t *hidden = (uint8_t *)malloc(cells);
            if (hidden && fread(hidden, 1, cells, file) == cells) {
                field->hidden = hidden;
                field->cells_wide = size[0];
                field->cells_high = size[1];
            } else {
                free(hidden);
            }
        }
    }
    fclose(file);
    if (!ok)
        Lufia2Hd2dFreeFrame(frame);
    return ok;
}
