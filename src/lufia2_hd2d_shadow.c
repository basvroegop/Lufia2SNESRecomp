#include "lufia2_hd2d_shadow.h"

#include <string.h>

#include "lufia2_hd2d.h"

/* The reference for this file is dev/sprites_hd2d/strip.py (outside the
 * repo); dev/sprites_hd2d/test_shadow.c checks the two agree on every frame
 * of every character sprite. */

enum {
    OUTLINE = 1,
    /* The lowest row is at least this share outline colour... */
    SHARE_NUM = 2,
    SHARE_DEN = 3,
    /* ... and the ellipse at least this wide. */
    MIN_WIDTH = 8,
    /* Rows of equal width in the ellipse's middle; more is a long dress. */
    MAX_PLATEAU = 4,
    /* Rows trusted when no row of the ellipse grows. */
    FLAT_ROWS = 2,
    /* Smallest group that may go (a row's end excepted), fewest in all. */
    MIN_PIECE = 2,
    MIN_REMOVED = 2,
    ROWS = LUFIA2_HD2D_SHADOW_MAX_ROWS,
    COLUMNS = LUFIA2_HD2D_SHADOW_MAX_WIDTH,
    ZONE = ROWS * COLUMNS,
};

_Static_assert(ZONE <= 65536, "zone positions must fit 16 bits");

typedef struct Picture {
    const uint8_t *index;
    size_t stride;
    int width, height;
} Picture;

static inline unsigned At(const Picture *p, int x, int y) {
    if (x < 0 || y < 0 || x >= p->width || y >= p->height)
        return 0;
    return p->index[(size_t)y * p->stride + (size_t)x] & 0x0fu;
}

static inline bool Colour(const Picture *p, int x, int y) {
    const unsigned v = At(p, x, y);
    return v != 0 && v != OUTLINE;
}

/* Touches a coloured pixel on one of its four sides. */
static inline bool NextToColour(const Picture *p, int x, int y) {
    return Colour(p, x - 1, y) || Colour(p, x + 1, y) ||
           Colour(p, x, y - 1) || Colour(p, x, y + 1);
}

/* An outline pixel that outlines a colour. */
static inline bool Rim(const Picture *p, int x, int y) {
    return At(p, x, y) == OUTLINE && NextToColour(p, x, y);
}

/* Closes a rim: lies between two rim pixels, or is the corner where the rim
 * turns round a coloured pixel diagonally next to it. */
static bool Joint(const Picture *p, int x, int y) {
    if ((Rim(p, x - 1, y) && Rim(p, x + 1, y)) ||
        (Rim(p, x, y - 1) && Rim(p, x, y + 1)))
        return true;
    for (int dx = -1; dx <= 1; dx += 2)
        for (int dy = -1; dy <= 1; dy += 2)
            if (Colour(p, x + dx, y + dy) && Rim(p, x + dx, y) &&
                Rim(p, x, y + dy))
                return true;
    return false;
}

/* On the picture's silhouette: transparent on one of its four sides. */
static inline bool OnEdge(const Picture *p, int x, int y) {
    return !At(p, x - 1, y) || !At(p, x + 1, y) || !At(p, x, y - 1) ||
           !At(p, x, y + 1);
}

static void Contact(const Picture *p, int bottom, const uint8_t *mask,
                    size_t mask_stride, Lufia2Hd2dShadow *out) {
    for (int y = bottom; y >= 0; y--) {
        int x0 = p->width, x1 = -1;
        for (int row = y; row >= y - 1 && row >= 0; row--) {
            const uint8_t *m = mask + (size_t)row * mask_stride;
            for (int x = 0; x < p->width; x++) {
                if (!At(p, x, row) || m[x])
                    continue;
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
            }
            /* The lowest row decides; the one above only widens it. */
            if (row == y && x1 < 0)
                break;
        }
        if (x1 >= 0) {
            out->contact_y = (int16_t)y;
            out->contact_x0 = (int16_t)x0;
            out->contact_x1 = (int16_t)(x1 + 1);
            return;
        }
    }
}

bool Lufia2Hd2dShadowFind(const uint8_t *index, size_t stride, int width,
                          int height, uint8_t *mask, size_t mask_stride,
                          Lufia2Hd2dShadow *out) {
    Lufia2Hd2dShadow result;
    memset(&result, 0, sizeof result);
    result.contact_y = -1;
    if (!index || !mask || width <= 0 || height <= 0) {
        if (out)
            *out = result;
        return false;
    }
    for (int y = 0; y < height; y++)
        memset(mask + (size_t)y * mask_stride, 0, (size_t)width);
    const Picture pic = {index, stride, width, height};
    const Picture *p = &pic;

    int bottom = -1;
    for (int y = height - 1; y >= 0 && bottom < 0; y--)
        for (int x = 0; x < width; x++)
            if (At(p, x, y)) {
                bottom = y;
                break;
            }
    if (bottom < 0) {
        if (out)
            *out = result;
        return false;
    }
    if (width > COLUMNS) {
        Contact(p, bottom, mask, mask_stride, &result);
        if (out)
            *out = result;
        return false;
    }

    /* Extents of the lowest rows; [i] is row bottom - i. */
    const int rows = bottom + 1 < ROWS ? bottom + 1 : ROWS;
    int left[ROWS], right[ROWS];
    for (int i = 0; i < rows; i++) {
        left[i] = width;
        right[i] = -1;
        for (int x = 0; x < width; x++)
            if (At(p, x, bottom - i)) {
                if (x < left[i]) left[i] = x;
                right[i] = x;
            }
    }
#define SPAN(i) (right[i] >= 0 ? right[i] - left[i] + 1 : 0)

    /* 1. Is there a shadow, and how big is it? */
    int opaque = 0, dark = 0;
    for (int x = 0; x < width; x++) {
        const unsigned v = At(p, x, bottom);
        opaque += v != 0;
        dark += v == OUTLINE;
    }
    int i = 0, grow = 0, plateau = 1, tall = 0;
    if (dark * SHARE_DEN >= opaque * SHARE_NUM && opaque == SPAN(0)) {
        while (i + 1 < rows && SPAN(i + 1) > SPAN(i) &&
               left[i + 1] <= left[i] && right[i + 1] >= right[i]) {
            i++;
            grow++;
        }
        while (i + 1 < rows && plateau < MAX_PLATEAU &&
               SPAN(i + 1) == SPAN(i) &&
               left[i + 1] - left[i] <= 1 && left[i] - left[i + 1] <= 1) {
            i++;
            plateau++;
        }
        if (SPAN(i) >= MIN_WIDTH) {
            /* No row grows: the ellipse is cut off by the picture's sides
             * or a robe hides it; only its lowest rows are trusted. */
            tall = grow ? 2 * grow + plateau
                        : (plateau < FLAT_ROWS ? plateau : FLAT_ROWS);
            if (tall > ROWS)
                tall = ROWS;
        }
    }
    if (!tall) {
        Contact(p, bottom, mask, mask_stride, &result);
        if (out)
            *out = result;
        return false;
    }
    const int widest = i;
    const int top = bottom - tall + 1;
    const int first = top > 0 ? top : 0;
    /* Span of each row of the ellipse; [r] is row top + r. */
    int span0[ROWS], span1[ROWS];
    for (int r = 0; r < tall; r++) {
        span0[r] = width;
        span1[r] = -1;
    }
    const int measured = grow + plateau < tall ? grow + plateau : tall;
    for (int k = 0; k < measured; k++) {
        span0[tall - 1 - k] = left[k];
        span1[tall - 1 - k] = right[k];
    }
    for (int k = 0; k < grow; k++)
        if (top + k >= 0) {
            span0[k] = left[k];
            span1[k] = right[k];
        }

    /* 2. Candidates, and 3. the flood from those on the silhouette. The
     * zone arrays hold rows first..bottom, `width` apart. */
    uint8_t cand[ZONE];
    uint16_t stack[ZONE];
    const size_t zone = (size_t)(bottom - first + 1) * (size_t)width;
    memset(cand, 0, zone);
    int sp = 0;
    for (int y = first; y <= bottom; y++) {
        const int r = y - top;
        for (int x = span0[r]; x <= span1[r]; x++) {
            if (At(p, x, y) != OUTLINE || NextToColour(p, x, y) ||
                Joint(p, x, y))
                continue;
            const int z = (y - first) * width + x;
            cand[z] = 1;
            if (OnEdge(p, x, y)) {
                mask[(size_t)y * mask_stride + (size_t)x] = 1;
                stack[sp++] = (uint16_t)z;
            }
        }
    }
    while (sp > 0) {
        const int z = stack[--sp];
        const int x = z % width, y = first + z / width;
        for (int dy = -1; dy <= 1; dy++)
            for (int dx = -1; dx <= 1; dx++) {
                const int nx = x + dx, ny = y + dy;
                if (nx < 0 || nx >= width || ny < first || ny > bottom)
                    continue;
                const int n = (ny - first) * width + nx;
                uint8_t *m = mask + (size_t)ny * mask_stride + (size_t)nx;
                if (cand[n] && !*m) {
                    *m = 1;
                    stack[sp++] = (uint16_t)n;
                }
            }
    }

    /* 4. Lone pixels stay, and so does everything when too few would go.
     * `cand` is reused as the visited mark, `stack` as the group. */
    memset(cand, 0, zone);
    int removed = 0;
    for (int y = first; y <= bottom; y++)
        for (int x = 0; x < width; x++) {
            const int z0 = (y - first) * width + x;
            if (!mask[(size_t)y * mask_stride + (size_t)x] || cand[z0])
                continue;
            int count = 0;
            cand[z0] = 1;
            stack[count++] = (uint16_t)z0;
            for (int k = 0; k < count; k++) {
                const int z = stack[k];
                const int px = z % width, py = first + z / width;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        const int nx = px + dx, ny = py + dy;
                        if (nx < 0 || nx >= width || ny < first || ny > bottom)
                            continue;
                        const int n = (ny - first) * width + nx;
                        if (mask[(size_t)ny * mask_stride + (size_t)nx] &&
                            !cand[n]) {
                            cand[n] = 1;
                            stack[count++] = (uint16_t)n;
                        }
                    }
            }
            bool lone = count < MIN_PIECE;
            /* A single pixel at the end of its row is a tip of the ellipse
             * showing beside a dress. */
            if (lone && count == 1)
                lone = x != left[bottom - y] && x != right[bottom - y];
            if (lone) {
                for (int k = 0; k < count; k++) {
                    const int z = stack[k];
                    mask[(size_t)(first + z / width) * mask_stride +
                         (size_t)(z % width)] = 0;
                }
            } else {
                removed += count;
            }
        }
    if (removed < MIN_REMOVED) {
        for (int y = first; y <= bottom; y++)
            memset(mask + (size_t)y * mask_stride, 0, (size_t)width);
        removed = 0;
    }
    if (removed) {
        result.found = true;
        result.removed = (uint16_t)removed;
        result.shadow_x0 = (int16_t)left[widest];
        result.shadow_x1 = (int16_t)(right[widest] + 1);
        result.shadow_y0 = (int16_t)top;
        result.shadow_y1 = (int16_t)(bottom + 1);
    }
#undef SPAN
    Contact(p, bottom, mask, mask_stride, &result);
    if (out)
        *out = result;
    return result.found;
}

/* Palette index of the pixel `sx`, `sy` of a sprite, flip already undone.
 * Characters lie sixteen to a row; a sprite's go across and down from its
 * first, each way wrapping on its own. */
static unsigned Pixel(const uint16_t *vram, unsigned chars, unsigned tile,
                      unsigned sx, unsigned sy) {
    enum { WORDS = 16 };
    const unsigned t = ((tile + (sx >> 3)) & 0x0fu) |
                       (((tile >> 4) + (sy >> 3)) & 0x0fu) << 4;
    const unsigned at = chars + t * WORDS + (sy & 7u);
    const uint16_t low = vram[at & 0x7fffu];
    const uint16_t high = vram[(at + 8u) & 0x7fffu];
    const unsigned bit = 7u - (sx & 7u);
    return ((low >> bit) & 1u) | (((low >> (8u + bit)) & 1u) << 1) |
           (((high >> bit) & 1u) << 2) | (((high >> (8u + bit)) & 1u) << 3);
}

void Lufia2Hd2dShadowPutIndices(const uint16_t *vram, unsigned chars,
                                unsigned tile, unsigned flip,
                                int sprite_width, int sprite_height,
                                int at_x, int at_y, uint8_t *index,
                                size_t stride, int width, int height) {
    if (!vram || !index)
        return;
    for (int y = 0; y < sprite_height; y++) {
        const int row = at_y + y;
        if (row < 0 || row >= height)
            continue;
        const unsigned sy =
            (unsigned)(flip & 2u ? sprite_height - 1 - y : y);
        for (int x = 0; x < sprite_width; x++) {
            const int column = at_x + x;
            if (column < 0 || column >= width)
                continue;
            const unsigned sx =
                (unsigned)(flip & 1u ? sprite_width - 1 - x : x);
            const unsigned v = Pixel(vram, chars, tile, sx, sy);
            if (v)
                index[(size_t)row * stride + (size_t)column] = (uint8_t)v;
        }
    }
}

/* ---- the whole field picture ------------------------------------------ */

enum {
    ACTOR_SIDE = 64,
    ENTRIES = 128,        /* LUFIA2_HD2D_OAM_SLOTS */
};

/* Is entry `index` the tile `column`, `row` of the grid that starts at entry
 * `first`? As the scene builder's GridMate. */
static bool GridMate(const Lufia2Hd2dFrame *frame, unsigned count,
                     unsigned first, unsigned index, unsigned column,
                     unsigned row) {
    if (index >= count)
        return false;
    const Lufia2Hd2dSprite *a = &frame->sprites[first];
    const Lufia2Hd2dSprite *b = &frame->sprites[index];
    return b->slot == a->slot + (index - first) && b->width == a->width &&
           b->height == a->height && b->palette == a->palette &&
           b->priority == a->priority &&
           b->x == a->x + (int)(column * a->width) &&
           b->y == a->y + (int)(row * a->height);
}

/* Entries, from `first` on, that form one row-major grid of tiles: one
 * actor, as the scene builder's GridTiles. */
static unsigned GridTiles(const Lufia2Hd2dFrame *frame, unsigned count,
                          unsigned first) {
    unsigned columns = 1;
    while (GridMate(frame, count, first, first + columns, columns, 0))
        columns++;
    unsigned rows = 1;
    for (;;) {
        unsigned column = 0;
        while (column < columns &&
               GridMate(frame, count, first, first + rows * columns + column,
                        column, rows))
            column++;
        if (column < columns)
            break;
        rows++;
    }
    return columns * rows;
}

typedef struct Box {
    int x0, y0, x1, y1;          /* picture columns and rows, end exclusive */
} Box;

/* Where entry `n` lies in the picture. */
static Box EntryBox(const Lufia2Hd2dFrame *frame, unsigned n, int left,
                    int top) {
    const Lufia2Hd2dSprite *s = &frame->sprites[n];
    Box box;
    box.x0 = (int)frame->native_x + s->x - left;
    box.y0 = s->y - top;
    box.x1 = box.x0 + s->width;
    box.y1 = box.y0 + s->height;
    return box;
}

/* Palette index of entry `n` at picture column `x`, row `y`: 0 where it is
 * transparent or does not reach. */
static unsigned EntryAt(const Lufia2Hd2dFrame *frame, unsigned n, int left,
                        int top, int x, int y) {
    const Lufia2Hd2dSprite *s = &frame->sprites[n];
    const Box box = EntryBox(frame, n, left, top);
    if (x < box.x0 || y < box.y0 || x >= box.x1 || y >= box.y1)
        return 0;
    const int dx = x - box.x0, dy = y - box.y0;
    const unsigned sx = (unsigned)(s->flip & 1u ? s->width - 1 - dx : dx);
    const unsigned sy = (unsigned)(s->flip & 2u ? s->height - 1 - dy : dy);
    return Pixel(frame->vram, frame->sprite_chars[(s->tile >> 8) & 1u],
                 s->tile, sx, sy);
}

/* One actor's drawn shadow, as a mask over its box. */
typedef struct Actor {
    unsigned start, end;         /* its OAM entries */
    Box box;
    bool found;
    uint8_t index[ACTOR_SIDE * ACTOR_SIDE];
    uint8_t mask[ACTOR_SIDE * ACTOR_SIDE];
} Actor;

static void FindActor(const Lufia2Hd2dFrame *frame, const bool *skip,
                      unsigned start, unsigned end, int left, int top,
                      Actor *actor) {
    actor->start = start;
    actor->end = end;
    actor->found = false;
    Box box = EntryBox(frame, start, left, top);
    for (unsigned k = start + 1; k < end; k++) {
        const Box b = EntryBox(frame, k, left, top);
        if (b.x0 < box.x0) box.x0 = b.x0;
        if (b.y0 < box.y0) box.y0 = b.y0;
        if (b.x1 > box.x1) box.x1 = b.x1;
        if (b.y1 > box.y1) box.y1 = b.y1;
    }
    actor->box = box;
    const int w = box.x1 - box.x0, h = box.y1 - box.y0;
    if ((skip && skip[start]) || w > ACTOR_SIDE || h > ACTOR_SIDE)
        return;
    memset(actor->index, 0, (size_t)(w * h));
    for (unsigned k = end; k-- > start;) {
        const Lufia2Hd2dSprite *s = &frame->sprites[k];
        const Box b = EntryBox(frame, k, left, top);
        Lufia2Hd2dShadowPutIndices(
            frame->vram, frame->sprite_chars[(s->tile >> 8) & 1u], s->tile,
            s->flip, s->width, s->height, b.x0 - box.x0, b.y0 - box.y0,
            actor->index, (size_t)w, w, h);
    }
    actor->found = Lufia2Hd2dShadowFind(actor->index, (size_t)w, w, h,
                                        actor->mask, (size_t)w, NULL);
}

static bool Masked(const Actor *actor, int x, int y) {
    const Box *b = &actor->box;
    return actor->found && x >= b->x0 && y >= b->y0 && x < b->x1 &&
           y < b->y1 &&
           actor->mask[(y - b->y0) * (b->x1 - b->x0) + (x - b->x0)] != 0;
}

static bool Overlap(Box a, Box b) {
    return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

unsigned Lufia2Hd2dShadowStrip(const Lufia2Hd2dFrame *frame,
                               const bool *skip, uint8_t *rgba,
                               size_t pitch_px, int left, int top, int width,
                               int height) {
    if (!frame || !frame->vram || !rgba || width <= 0 || height <= 0)
        return 0;
    const unsigned count =
        frame->sprite_count < ENTRIES ? frame->sprite_count : ENTRIES;
    const unsigned level = frame->brightness;

    /* Every entry's actor, by its first entry. */
    uint8_t first_of[ENTRIES];
    for (unsigned n = 0; n < count;) {
        const unsigned end = n + GridTiles(frame, count, n);
        for (unsigned k = n; k < end; k++)
            first_of[k] = (uint8_t)n;
        n = end;
    }

    /* The actor being stripped, and one other: the last one found lying
     * under it, kept for the next pixel. */
    Actor self, other;
    other.start = other.end = 0;
    unsigned cleared = 0;
    for (unsigned start = 0; start < count;) {
        unsigned end = start + 1;
        while (end < count && first_of[end] == start)
            end++;
        FindActor(frame, skip, start, end, left, top, &self);
        start = end;
        if (!self.found)
            continue;
        const Box box = self.box;
        const int w = box.x1 - box.x0;
        /* The entries of others that reach into its box. */
        uint8_t near[ENTRIES];
        unsigned nears = 0;
        for (unsigned k = 0; k < count; k++)
            if ((k < self.start || k >= self.end) &&
                Overlap(EntryBox(frame, k, left, top), box))
                near[nears++] = (uint8_t)k;

        const int y0 = box.y0 < 0 ? 0 : box.y0;
        const int y1 = box.y1 > height ? height : box.y1;
        const int x0 = box.x0 < 0 ? 0 : box.x0;
        const int x1 = box.x1 > width ? width : box.x1;
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                if (!self.mask[(y - box.y0) * w + (x - box.x0)])
                    continue;
                /* Whoever is drawn here: the first opaque entry. */
                unsigned q = 0;
                while (q < nears && near[q] < self.start &&
                       !EntryAt(frame, near[q], left, top, x, y))
                    q++;
                if (q < nears && near[q] < self.start)
                    continue;    /* in front of the shadow: leave it */
                /* What shows once the shadow is gone: the first other
                 * opaque entry that is not a drawn shadow itself. */
                unsigned under = ENTRIES, v = 0;
                for (q = 0; q < nears; q++) {
                    const unsigned k = near[q];
                    if ((v = EntryAt(frame, k, left, top, x, y)) == 0)
                        continue;
                    if (other.end == 0 || other.start != first_of[k]) {
                        unsigned e = first_of[k] + 1u;
                        while (e < count && first_of[e] == first_of[k])
                            e++;
                        FindActor(frame, skip, first_of[k], e, left, top,
                                  &other);
                    }
                    if (!Masked(&other, x, y)) {
                        under = k;
                        break;
                    }
                }
                uint8_t *out =
                    rgba + ((size_t)y * pitch_px + (size_t)x) * 4u;
                if (under < ENTRIES) {
                    const unsigned colour =
                        frame->sprite_cgram[(unsigned)frame->sprites[under]
                                                    .palette * 16u + v];
                    out[0] = (uint8_t)((colour & 0x1fu) * 255u / 31u *
                                       level / 15u);
                    out[1] = (uint8_t)(((colour >> 5) & 0x1fu) * 255u /
                                       31u * level / 15u);
                    out[2] = (uint8_t)(((colour >> 10) & 0x1fu) * 255u /
                                       31u * level / 15u);
                    out[3] = 255;
                } else {
                    memset(out, 0, 4);
                }
                cleared++;
            }
    }
    return cleared;
}

bool Lufia2Hd2dShadowIsCharacter(unsigned sprite_id) {
    /* A bit per id, from dev/sprites_hd2d/characters.txt: the kinds held,
     * npc, pose, boss and dier. */
    static const uint32_t kCharacters[8] = {
        0xffffffffu, 0xffff8ebfu, 0x7dff807fu, 0x1ff0e311u,
        0x00002000u, 0x00000000u, 0x00000000u, 0x00000000u,
    };
    return sprite_id < 256u &&
           ((kCharacters[sprite_id >> 5] >> (sprite_id & 31u)) & 1u) != 0;
}
