#ifndef LUFIA2_HD2D_SHADOW_H
#define LUFIA2_HD2D_SHADOW_H

/* The foot shadow drawn into Lufia II's field characters.
 *
 * Every field character carries a dark ellipse under its feet, part of its
 * lowest tile row and drawn in the outline colour, palette index 1 (the
 * darkest entry of every OBJ palette). A staged scene casts shadows of its
 * own, so the drawn one is taken out of the picture the game draws, at run
 * time; no graphics are stored.
 *
 * What goes, in one composed actor picture (all of its OAM tiles):
 *  1. The ellipse is found from the bottom up: one unbroken run of mostly
 *     outline colour on the lowest row, rows that grow wider, a middle that
 *     stays as wide; its upper half mirrors the lower. Nothing outside it
 *     is touched.
 *  2. In it, an outline pixel goes only when it outlines no coloured pixel
 *     and does not close the rim of one (between two rim pixels, or the
 *     corner of a rim): shoes, hems and legs keep their outline.
 *  3. ... and only when it hangs together with such pixels on the picture's
 *     silhouette: a dark pocket shut in by the body stays.
 *  4. A lone pixel stays unless it is the end of its row; a single pixel in
 *     all is not enough.
 * When in doubt a pixel stays: a speck of shadow left is better than a bite
 * out of a shoe.
 *
 * Pure function of the pixels: no allocation, no state, reentrant. A 16x32
 * character costs a few thousand pixel tests. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    /* Widest picture looked at; a wider one is left as it is. */
    LUFIA2_HD2D_SHADOW_MAX_WIDTH = 256,
    /* Rows of the tallest ellipse looked at (the game's are 6 to 9). */
    LUFIA2_HD2D_SHADOW_MAX_ROWS = 16,
};

typedef struct Lufia2Hd2dShadow {
    /* A drawn shadow was found; `removed` pixels are set in the mask. */
    bool found;
    uint16_t removed;
    /* Where the feet meet the ground once the shadow is gone: the lowest
     * row that keeps picture, and the columns kept on it and the row above
     * (exclusive end). Set whether a shadow was found or not; -1 when the
     * picture is empty. */
    int16_t contact_y;
    int16_t contact_x0, contact_x1;
    /* The ellipse the artist drew, exclusive ends; its middle is the point
     * the character stands on. All zero when none was found. The top may
     * lie above row 0 when the picture is cut off there. */
    int16_t shadow_x0, shadow_y0, shadow_x1, shadow_y1;
} Lufia2Hd2dShadow;

/* Looks for the drawn shadow in one actor picture.
 *
 * `index` holds one byte per pixel, rows `stride` bytes apart: the palette
 * index the sprite has there in its low four bits, 0 where it is
 * transparent; the high bits are ignored (the palette number may live
 * there). `mask` gets one byte per pixel, rows `mask_stride` apart: 1 where
 * the picture is to be cleared, 0 elsewhere; all `width` x `height` of it
 * are written. Returns `found`; `out` may be NULL. */
bool Lufia2Hd2dShadowFind(const uint8_t *index, size_t stride, int width,
                          int height, uint8_t *mask, size_t mask_stride,
                          Lufia2Hd2dShadow *out);

/* The whole field picture at once: what the scene builder calls after it
 * has drawn the frame's sprites (DrawSprites) and before it boxes them.
 *
 * Groups `frame->sprites` into actors as the scene builder does (a grid of
 * equal tiles in consecutive OAM slots; a loose tile is an actor of its
 * own), rebuilds each actor's palette indices from `frame->vram`, finds its
 * drawn shadow and takes it out of `rgba`: straight RGBA8, rows `pitch_px`
 * pixels apart, whose first pixel is frame column `left`, row `top` (the
 * layout PutSprite draws into). A removed pixel gets all four bytes 0, or,
 * where an actor later in OAM lies under it, that actor's own pixel at the
 * frame's brightness; where an actor earlier in OAM covers it, it is left.
 *
 * `skip`, when not NULL, has one entry per OAM entry: an actor whose first
 * entry is marked is left as drawn (monsters, chests; see
 * Lufia2Hd2dShadowIsCharacter). Actors wider or taller than 64 pixels are
 * left too. Returns the number of pixels taken out. */
struct Lufia2Hd2dFrame;
unsigned Lufia2Hd2dShadowStrip(const struct Lufia2Hd2dFrame *frame,
                               const bool *skip, uint8_t *rgba,
                               size_t pitch_px, int left, int top, int width,
                               int height);

/* Whether a field sprite id is a character with a drawn shadow worth
 * taking out: hero, party member, townsperson, a pose of one, a Sinistral,
 * an animal. Monsters, chests and other objects, vehicles, effects and the
 * loose shadow sprites are not. The id is the index into the descriptor
 * table at $CF:F000; the game keeps it per actor slot in WRAM at
 * $05D2 + slot ($83:A9EA). The list is dev/sprites_hd2d/characters.txt,
 * read off the American ROM. */
bool Lufia2Hd2dShadowIsCharacter(unsigned sprite_id);

/* Draws the palette indices of one OAM entry into an index picture, read
 * from VRAM the way the scene builder draws field sprites: `chars` is the
 * word address of the entry's character table (the frame's
 * sprite_chars[(tile >> 8) & 1]), `tile` its character, `flip` bit 0
 * mirrored left to right and bit 1 top to bottom. The entry's top-left
 * lands on column `at_x`, row `at_y` of the picture; what falls outside is
 * left out. Only opaque pixels are written. Draw an actor's entries last to
 * first, so that the first ends up on top as on the PPU. */
void Lufia2Hd2dShadowPutIndices(const uint16_t *vram, unsigned chars,
                                unsigned tile, unsigned flip,
                                int sprite_width, int sprite_height,
                                int at_x, int at_y, uint8_t *index,
                                size_t stride, int width, int height);

#endif
