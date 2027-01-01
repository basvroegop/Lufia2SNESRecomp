#include "lufia2_hd2d.h"

#include <stdlib.h>
#include <string.h>

#include "lufia2_battle.h"
#include "lufia2_hd2d_shadow.h"
#include "lufia2_hd2d_town.h"
#include "lufia2_intro_mode7_world.h"
#include "lufia2_map_load.h"
#include "lufia2_map_visibility.h"
#include "lufia2_map_widescreen.h"
#include "widescreen.h"
#include "lufia2_program.h"
#include "lufia2_runtime.h"
#include "cpu_state.h"
#include "decomp_bridge/cpu_state_adapter.h"
#include "lufia2/actor.h"
#include "lufia2/field.h"
#include "snes/interp_bridge.h"
#include "snes/ppu.h"
#include "snesrecomp_platform/snes_ppu_mode7.h"

/* Battle records the capture reads. Presentation only: none is written. */
enum {
    /* 1 while enemies are BG2 tiles, 2 while they are OBJ. */
    WRAM_SPRITE_BUILD_MODE = 0x15ab,
    WRAM_ENEMY_GROUP_IDS = 0x1300,       /* three graphics groups */
    WRAM_ENEMY_GROUP_WIDTHS = 0x1315,    /* in 16-pixel tiles */
    WRAM_ENEMY_GROUP_HEIGHTS = 0x1318,
    WRAM_ENEMY_X = 0x132d,               /* six slots, top-left */
    WRAM_ENEMY_Y = 0x1333,
    WRAM_ENEMY_GROUP_KEYS = 0x1345,      /* $FF: slot empty */
    ENEMY_GROUPS = 3,
    ENEMIES_ON_BG2 = 1,
};

_Static_assert(LUFIA2_HD2D_MAX_WIDTH == kPpuBufWidth,
               "HD-2D surfaces must hold the widest PPU frame");

static const PpuOverlaySource kSources[LUFIA2_HD2D_LAYERS] = {
    kPpuOverlaySource_Bg1,
    kPpuOverlaySource_Bg2,
    kPpuOverlaySource_Bg3,
    kPpuOverlaySource_Obj,
};

/* Full-frame surfaces in the framebuffer's coordinate system. */
static uint32_t s_surface[LUFIA2_HD2D_LAYERS]
                         [LUFIA2_HD2D_MAX_WIDTH * LUFIA2_HD2D_HEIGHT];
static uint32_t s_flat[LUFIA2_HD2D_MAX_WIDTH * LUFIA2_HD2D_HEIGHT];
static Lufia2Hd2dFrame s_frame;
static bool s_enabled[LUFIA2_HD2D_KINDS] = {true, true, true};
static bool s_available;
static bool s_armed;
static bool s_valid;
/* A battle's panels have been seen since it came up. */
static bool s_battle_opened;
/* Where the routine's window was not seen: how much wider than its own
 * window the actors let in lie (DecodeFieldSprites). Zero while no field is
 * staged. */
static unsigned s_sprite_margin;
/* How much more than the game's window the staged view shows: pixels
 * beside it, rows above and below. Zero while no field is staged. */
static unsigned s_reach_beside, s_reach_above, s_reach_below;
/* The window the game's sprite routine last tested its actors against, as
 * the hook read it: map pixels. */
typedef struct SpriteWindow {
    bool seen;
    uint16_t page;               /* the direct page the routine runs on */
    uint16_t left, right, top, bottom;
} SpriteWindow;
/* As the routine is running, and as it stood for the frame being taken. */
static SpriteWindow s_sprite_window, s_frame_window;
/* The frame before's: OAM may still hold what that run wrote, so an actor
 * in either window is one whose entries may be there. */
static SpriteWindow s_frame_window_before;

/* The actors past the game's window that the staged view still shows. The
 * game is not asked for them and nothing of it is written: its routine
 * runs again, as it is, over a copy of WRAM and for a window as large as
 * the view, and what it writes there says how each of those actors is
 * drawn and where. Its picture is in VRAM where the game last loaded it;
 * where the game has gone on to another frame since, or never loaded one,
 * the game data has it, and it goes into the staged copy of VRAM alone.
 *
 * The widescreen pass lets in actors past the game's window as well, and
 * lists them for the PPU: an entry wholly above or below the screen is
 * parked at row 240 there, and only the nine and eight bits of its place
 * are kept. That shows nothing in 2D, but the staged view sees those rows,
 * and stood a parked head and body on top of one another, up to four cells
 * from their actor (2026-12-30, the Steam Deck build: the people across
 * the street slid along and came apart, and were right again a step
 * further sideways, where that pass ends). So whoever stands past the
 * game's own window, or in it with an entry parked, is taken from this
 * run, listed or not. */
enum { REACH_ENTRIES = LUFIA2_HD2D_OAM_SLOTS, REACH_ACTORS = 0x48 };
typedef struct ReachEntry {
    int16_t x, y;                /* screen pixels, the corner */
    uint16_t attribute;          /* tile and attributes, as in OAM */
    uint8_t actor;
} ReachEntry;
typedef struct ReachUpload {
    bool wanted;                 /* VRAM does not hold its frame */
    bool known;                  /* where the game data has it */
    uint32_t source;             /* bus address of the first half */
    uint16_t vram, bytes;        /* word address; bytes in each half */
} ReachUpload;
typedef struct Reach {
    bool valid;
    unsigned count;
    ReachEntry entry[REACH_ENTRIES];
    ReachUpload upload[REACH_ACTORS];
    bool drawn[REACH_ACTORS];    /* listed for the PPU by that run */
    bool own[REACH_ACTORS];      /* in the game's own window, none parked */
    bool placed[REACH_ACTORS];   /* has its entries above */
    /* The PPU's list of that run is known entry by entry, and which of its
     * entries are of actors that are not in its own window (own). */
    bool listed;
    bool past[LUFIA2_HD2D_OAM_SLOTS];
    unsigned end;                /* the entry after its last */
    uint16_t oam[2 * LUFIA2_HD2D_OAM_SLOTS]; /* as it left them in WRAM */
    uint32_t generation;         /* of the map load it ran for */
} Reach;
/* As the routine is running, its last run and the one before (whichever
 * run's entries OAM holds). */
static Reach s_reach, s_frame_reach, s_frame_reach_before;
/* A run has come to its end since the last frame taken. */
static bool s_reach_done;
/* Where the routine keeps what is read of it (Reach). */
enum {
    REACH_DP_COUNT = 0x60,       /* written once the sort is done */
    REACH_DP_RECORD = 0xab,      /* the actor's slot times 3 */
    REACH_OAM = 0x0100,          /* the routine's copy of OAM, low table */
    REACH_UPLOAD_CURSOR = 0x0732,
    REACH_UPLOAD_SOURCE = 0x05c2,
    REACH_UPLOAD_BANK = 0x11d9,
    REACH_UPLOAD_VRAM = 0x11e9,
    REACH_UPLOAD_BYTES = 0x11f9,
    REACH_FRAME = 0x066a,        /* an actor's frame */
    REACH_FRAME_LOADED = 0x1471, /* the frame last sent to VRAM */
    REACH_OBJECT_LINK = 0x1e37e, /* an object drawn from another's picture */
    REACH_FIRST_OBJECT = 0x28,
    REACH_RELOAD = 0x20,         /* an object's picture is to be sent */
    REACH_SORTED = 0xe300,       /* the routine's list, a word per actor */
    REACH_ENTRY_FIRST = 16,
    /* How far past the game's window the widescreen pass lets actors in:
     * lufia2_sprite_visibility.c. */
    WIDE_PASS_BESIDE = 64,
    WIDE_PASS_ABOVE_BELOW = 64,
};
_Static_assert(LUFIA2_HD2D_TOWN_BESIDE >= WIDE_PASS_BESIDE &&
                   LUFIA2_HD2D_TOWN_ABOVE >= WIDE_PASS_ABOVE_BELOW &&
                   LUFIA2_HD2D_TOWN_BELOW <= WIDE_PASS_ABOVE_BELOW,
               "the run's window holds the widescreen pass's");
/* The run whose list OAM holds in the frame being taken, if known. */
static const Reach *s_reach_staged;
/* What is drawn of them in the frame being taken. */
static ReachEntry s_reach_shown[REACH_ENTRIES];
static unsigned s_reach_shown_count;

extern uint8_t g_ram[0x20000];
/* The running game's image, where the routine reads its table of OAM
 * entries per shape. */
extern const uint8_t *g_rom;

/* The world map's plane, as the PPU holds it. */
static uint8_t s_ring_tiles[SNESRECOMP_MODE7_TEXTURE_TEXELS];
static uint8_t s_plane_chars[LUFIA2_HD2D_PLANE_CHAR_BYTES];

void Lufia2Hd2dSetEnabled(Lufia2Hd2dKind kind, bool enabled) {
    if ((unsigned)kind < LUFIA2_HD2D_KINDS)
        s_enabled[kind] = enabled;
}

void Lufia2Hd2dSetAvailable(bool available) { s_available = available; }

bool Lufia2Hd2dEnabled(Lufia2Hd2dKind kind) {
    /* Everything the capture reads in the game is where the American
     * program keeps it. */
    return (unsigned)kind < LUFIA2_HD2D_KINDS && s_enabled[kind] &&
           s_available && !Lufia2ProgramIsJapanese();
}


bool Lufia2Hd2dBeginFrame(Ppu *ppu, const Lufia2BattleState *battle,
                         Lufia2Hd2dShown shown, unsigned frame_width,
                         unsigned extra, int *render_flags) {
    s_armed = false;
    if (!ppu || !battle || frame_width < kPpuXPixels ||
        frame_width > LUFIA2_HD2D_MAX_WIDTH ||
        extra * 2u != frame_width - kPpuXPixels)
        return false;
    /* Battle draws in Mode 1, which is what layer extraction is wired for;
     * the world map is Mode 7, of which only the sprites are extracted. */
    if (battle->active && battle->display_ready && PPU_mode(ppu) == 1 &&
        Lufia2Hd2dEnabled(LUFIA2_HD2D_BATTLE))
        s_frame.kind = LUFIA2_HD2D_BATTLE;
    else if (shown == LUFIA2_HD2D_SHOWN_WORLD_MAP && !battle->active &&
             PPU_mode(ppu) == 7 && Lufia2Hd2dEnabled(LUFIA2_HD2D_WORLD_MAP))
        s_frame.kind = LUFIA2_HD2D_WORLD_MAP;
    else if (shown == LUFIA2_HD2D_SHOWN_FIELD && !battle->active &&
             PPU_mode(ppu) == 1 && Lufia2Hd2dEnabled(LUFIA2_HD2D_MAP))
        s_frame.kind = LUFIA2_HD2D_MAP;
    else
        return false;

    PpuClearOverlayCaptures(ppu);
    PpuClearOverlayBindings(ppu);
    for (unsigned i = 0; i < LUFIA2_HD2D_LAYERS; i++) {
        /* Flags 0: a copy. The authentic frame stays complete, so every
         * fallback and every non-Battle consumer sees what it always saw. */
        if (!PpuBindOverlaySurface(ppu, kSources[i], (uint8_t *)s_surface[i],
                                   (size_t)frame_width * 4) ||
            !PpuSetOverlayCapture(ppu, kSources[i], -(int)extra, 0,
                                  (int)frame_width, LUFIA2_HD2D_HEIGHT, 0)) {
            PpuClearOverlayCaptures(ppu);
            PpuClearOverlayBindings(ppu);
            return false;
        }
    }
    if (render_flags)
        *render_flags |= kPpuRenderFlags_NewRenderer;

    s_frame.width = frame_width;
    s_frame.height = LUFIA2_HD2D_HEIGHT;
    s_frame.native_x = extra;
    s_frame.background_id = battle->background_id;
    s_armed = true;
    return true;
}

static void SpriteSize(unsigned obsel_size, bool large,
                       uint8_t *width, uint8_t *height) {
    static const uint8_t kSizes[8][2][2] = {
        {{8, 8}, {16, 16}},  {{8, 8}, {32, 32}},   {{8, 8}, {64, 64}},
        {{16, 16}, {32, 32}}, {{16, 16}, {64, 64}}, {{32, 32}, {64, 64}},
        {{16, 32}, {32, 64}}, {{16, 32}, {32, 32}},
    };
    *width = kSizes[obsel_size & 7u][large][0];
    *height = kSizes[obsel_size & 7u][large][1];
}

static void DecodeSprites(const Ppu *ppu, Lufia2Hd2dFrame *frame) {
    frame->sprite_count = 0;
    for (unsigned slot = 0; slot < LUFIA2_HD2D_OAM_SLOTS; slot++) {
        const unsigned index = slot * 2u;
        const uint8_t high = ppu->highOam[index >> 3] >> (index & 7u);
        Lufia2Hd2dSprite sprite;
        SpriteSize(PPU_objSize(ppu), (high & 2u) != 0,
                   &sprite.width, &sprite.height);

        int x = ppu->oam[index] & 0xff;
        int y = ppu->oam[index] >> 8;
        if (high & 1u) x -= 256;
        /* Rows wrap at 256; a sprite hanging over the top edge is drawn. */
        if (y >= LUFIA2_HD2D_HEIGHT && y + sprite.height > 256) y -= 256;
        if (y >= LUFIA2_HD2D_HEIGHT || x <= -(int)sprite.width)
            continue;

        const uint16_t attribute = ppu->oam[index + 1u];
        sprite.x = (int16_t)x;
        sprite.y = (int16_t)y;
        sprite.priority = (uint8_t)((attribute >> 12) & 3u);
        sprite.palette = (uint8_t)((attribute >> 9) & 7u);
        sprite.slot = (uint8_t)slot;
        sprite.flip = (uint8_t)(attribute >> 14);
        sprite.tile = (uint16_t)(attribute & 0x01ffu);
        frame->sprite_owner[frame->sprite_count] = 0;
        frame->sprites[frame->sprite_count++] = sprite;
    }
}

static void DecodeEnemies(const uint8_t *wram, Lufia2Hd2dFrame *frame) {
    frame->enemy_count = 0;
    frame->enemies_on_bg2 = false;
    if (!wram)
        return;
    frame->enemies_on_bg2 = wram[WRAM_SPRITE_BUILD_MODE] == ENEMIES_ON_BG2;
    for (unsigned slot = 0; slot < LUFIA2_HD2D_ENEMIES; slot++) {
        const uint8_t key = wram[WRAM_ENEMY_GROUP_KEYS + slot];
        if (key == 0xffu)
            continue;
        Lufia2Hd2dEnemy enemy = {
            (int16_t)wram[WRAM_ENEMY_X + slot],
            (int16_t)wram[WRAM_ENEMY_Y + slot], 32, 32,
        };
        for (unsigned group = 0; group < ENEMY_GROUPS; group++) {
            if (wram[WRAM_ENEMY_GROUP_IDS + group] != key)
                continue;
            if (wram[WRAM_ENEMY_GROUP_WIDTHS + group])
                enemy.width =
                    (uint16_t)(wram[WRAM_ENEMY_GROUP_WIDTHS + group] * 16u);
            if (wram[WRAM_ENEMY_GROUP_HEIGHTS + group])
                enemy.height =
                    (uint16_t)(wram[WRAM_ENEMY_GROUP_HEIGHTS + group] * 16u);
            break;
        }
        frame->enemies[frame->enemy_count++] = enemy;
    }
}

/* The plane behind the world map's picture, or false when this frame's
 * picture is not a plain window on it: the game tilts and turns the plane
 * itself for some scenes, and those keep their own presentation. */
static bool CapturePlane(Lufia2Hd2dFrame *frame) {
    static SnesRecompMode7Line lines[LUFIA2_HD2D_HEIGHT];
    static SnesRecompMode7Line world_lines[LUFIA2_HD2D_HEIGHT];
    SnesPpuFrameCapture capture;
    SnesRecompMode7MapSource world;
    const SnesRecompMode7Line *first = lines;
    Lufia2Hd2dPlane *plane = &frame->plane;

    if (!Lufia2CapturePpuFrame(&capture, frame->width, frame->native_x) ||
        snesrecomp_ppu_mode7_supports(&capture) != SNES_PPU_SUPPORTED ||
        !snesrecomp_ppu_mode7_compile_lines(&capture, lines,
                                            LUFIA2_HD2D_HEIGHT) ||
        !snesrecomp_ppu_mode7_unpack_vram(capture.vram, s_ring_tiles,
                                          s_plane_chars))
        return false;
    for (unsigned y = 0; y < LUFIA2_HD2D_HEIGHT; y++) {
        if (lines[y].step_x != 256 || lines[y].step_y != 0 ||
            lines[y].start_x != lines[0].start_x ||
            ((lines[y].start_y - lines[0].start_y) &
             SNESRECOMP_MODE7_COORD_MASK) != y * 256u)
            return false;
    }

    /* The PPU holds a 1024-pixel ring of the world, enough for a view
     * straight down; a tilted one sees past it, so prefer the whole world. */
    plane->tiles = s_ring_tiles;
    plane->tiles_wide = plane->tiles_high = SNESRECOMP_MODE7_TEXTURE_DIM;
    if (Lufia2IntroMode7WorldPrepare(&capture, lines, LUFIA2_HD2D_HEIGHT,
                                     world_lines, LUFIA2_HD2D_HEIGHT,
                                     &world) == LUFIA2_INTRO_WORLD_READY) {
        plane->tiles = world.tiles;
        plane->tiles_wide = world.width_tiles;
        plane->tiles_high = world.height_tiles;
        plane->terrain = Lufia2IntroMode7WorldTerrain(
            &plane->terrain_wide, &plane->terrain_high);
        first = world_lines;
    }
    plane->chars = s_plane_chars;
    plane->origin_x = (float)first->start_x / 256.0f;
    plane->origin_y = (float)first->start_y / 256.0f;
    memcpy(plane->cgram, capture.cgram, sizeof plane->cgram);
    return true;
}

/* ---- field --------------------------------------------------------- */

enum {
    /* Pixels of map taken beyond the picture: the tilted camera sees past
     * its top most of all. */
    FIELD_BESIDE = 64,
    FIELD_ABOVE = 112,
    FIELD_BELOW = 48,
    /* The game streams its tilemaps a column or a row at a time behind the
     * edges of the screen, so only tiles well inside it are read from them. */
    FIELD_SAFE_X0 = 16,
    FIELD_SAFE_X1 = 240,
    FIELD_SAFE_Y0 = 8,
    FIELD_SAFE_Y1 = 208,
    FIELD_CHARS = 0x4000,            /* VRAM word address, both layers */
    FIELD_CHAR_WORDS = 16,
    FIELD_TILES = 1024,
    FIELD_BLOCKS = 1024,
    FIELD_MAX_CELLS = 16384,
    /* A surface, as against a picture of something: a block the lower layer
     * draws at least one cell in this many of the whole map with. Forest
     * canopy, grass and paving are; a roof, though it repeats, is not. */
    FIELD_TEXTURE_SHARE = 25,
    WRAM_PLAYER_X = 0x1ddae,         /* map pixels, 16 to a cell */
    WRAM_PLAYER_Y = 0x1de3e,
    WRAM_MAP_ID = 0x05ac,
    /* The field's actors: where each stands, by the same two tables the
     * party leader heads, and what takes one off the screen. */
    FIELD_ACTORS = 0x48,
    WRAM_ACTOR_X = WRAM_PLAYER_X,
    WRAM_ACTOR_Y = WRAM_PLAYER_Y,
    WRAM_ACTOR_STATE = 0x0622,
    /* A byte a slot: the steps left of what an actor's picture is doing,
     * and which of the animations that is. A jump over or off a ledge is
     * one, whichever way it goes; laying a bomb and walking off are others,
     * on which one stays on the ground. */
    WRAM_ACTOR_JUMP = 0x1dfae,
    WRAM_ACTOR_JUMP_KIND = 0x1e1ae,
    ACTOR_JUMP_KIND = 0x07,
    WRAM_ACTOR_DRAW = 0x1e316,
    WRAM_ACTOR_LOOK = 0x05d2,        /* its sprite, as $83:A9EA keeps it */
    ACTOR_STATE_GONE = 0x04,
    ACTOR_DRAW_HIDDEN = 0x80,
    /* How far from its actor a sprite of it may lie, and still be its. */
    ACTOR_REACH = 48,
    /* An actor's place is the top row of the tile its feet are in; its
     * feet end this many rows lower (the bottom of its picture). */
    ACTOR_FEET_ROWS = 15,
    /* The sprite routine, $83:A21A, has just stored its window in direct
     * page $54..$5A when it comes to this instruction. */
    SPRITE_WINDOW_PC = 0x83a295,
    SPRITE_WINDOW_LEFT = 0x54,
    SPRITE_WINDOW_RIGHT = 0x56,
    SPRITE_WINDOW_TOP = 0x58,
    SPRITE_WINDOW_BOTTOM = 0x5a,
    /* The staged view shows a little more than the frame, and a sprite is
     * as wide as a cell. */
    SPRITE_MARGIN = 32,
    /* Where the routine takes its camera from, and how its window lies
     * about it: an actor is drawn when its place plus $30, $20 is inside. */
    WRAM_SPRITE_CAMERA_X = 0x1220,
    WRAM_SPRITE_CAMERA_Y = 0x1228,
    SPRITE_WINDOW_X0 = 0x20,
    SPRITE_WINDOW_X1 = 0x130,
    SPRITE_WINDOW_Y0 = 0x10,
    SPRITE_WINDOW_Y1 = 0x110,
    SPRITE_PLACE_X = 0x30,
    SPRITE_PLACE_Y = 0x20,
    /* The routine has written one actor's entries when it comes to this
     * instruction, the one after its call through the table at $A48A. On
     * its direct page then: the actor's slot, the corner its entries were
     * placed from (screen pixels, sixteen bits), its first entry and the
     * one after its last. Entries go to OAM's low table in WRAM, from entry
     * 16 on, and to 128 at most: one more would land on what follows. */
    SPRITE_ACTOR_DONE_PC = 0x83a464,
    SPRITE_SHAPE_ENTRIES_ROM = 0x1abf4,
    SPRITE_DP_ACTOR = 0xa7,
    SPRITE_DP_X = 0x8f,
    SPRITE_DP_Y = 0x91,
    SPRITE_DP_FIRST = 0x94,
    SPRITE_DP_NEXT = 0x5f,
    SPRITE_OAM = 0x0100,
    SPRITE_OAM_ROOM = LUFIA2_HD2D_OAM_SLOTS - 16,
    WRAM_ACTOR_SHAPE = 0x1e216,
    /* Below the screen, and too far below for a sprite of 32 rows to reach
     * round to its top. */
    OFF_SCREEN_ROW = 0xe0,
    /* Two bits of an actor's drawing byte move it in the routine's order:
     * to the back, or to the front. */
    ACTOR_DRAW_BEHIND = 0x01,
    ACTOR_DRAW_BEFORE = 0x02,
    TILE_NUMBER = 0x03ff,
    TILE_PRIORITY = 0x2000,
};

static uint16_t s_field_lower[LUFIA2_HD2D_FIELD_MAX_WIDE *
                              LUFIA2_HD2D_FIELD_MAX_HIGH];
static uint16_t s_field_upper[LUFIA2_HD2D_FIELD_MAX_WIDE *
                              LUFIA2_HD2D_FIELD_MAX_HIGH];
static uint16_t s_field_veil[LUFIA2_HD2D_FIELD_MAX_WIDE *
                             LUFIA2_HD2D_FIELD_MAX_HIGH];
static uint8_t s_field_facts[LUFIA2_HD2D_FIELD_MAX_WIDE *
                             LUFIA2_HD2D_FIELD_MAX_HIGH];
/* On a map of rooms: which cells of the whole map are another room's. */
static uint8_t s_field_hidden[FIELD_MAX_CELLS];
static uint16_t s_vram[LUFIA2_HD2D_VRAM_WORDS];

/* Which cells of the map someone can stand on. */
static uint8_t s_open[FIELD_MAX_CELLS];
static uint16_t s_queue[FIELD_MAX_CELLS];
static uint8_t s_ground_blocks[FIELD_BLOCKS / 8];
static uint16_t s_block_cells[FIELD_BLOCKS];
enum { ROOM_MARKS = 16 };      /* the smallest room's outline has more */
static bool s_map_rooms;
/* Characters the upper layer draws on the map's walls. */
static uint8_t s_wall_tiles[FIELD_TILES / 8];

/* What the game animates, learnt by watching: water and lava are tiles it
 * redraws or palette rows it cycles. Kept per map, so only the first visit
 * has anything to learn. */
static uint8_t s_cycled_rows[256];
static uint8_t s_animated[256][FIELD_TILES / 8];
static struct {
    bool primed;
    uint32_t generation;
    uint8_t map_id;
    uint16_t cgram[128];
    uint16_t chars[FIELD_TILES * FIELD_CHAR_WORDS];
} s_watch;

static void WatchAnimation(const Ppu *ppu, const uint16_t *cgram, uint8_t map_id) {
    const uint16_t *chars = ppu->vram + FIELD_CHARS;
    const uint32_t generation = Lufia2MapLoadGeneration();
    if (s_watch.primed && s_watch.generation == generation &&
        s_watch.map_id == map_id) {
        for (unsigned row = 0; row < 8u; row++)
            if (memcmp(s_watch.cgram + row * 16u, cgram + row * 16u,
                       16u * sizeof(uint16_t)))
                s_cycled_rows[map_id] |= (uint8_t)(1u << row);
        for (unsigned tile = 0; tile < FIELD_TILES; tile++)
            if (memcmp(s_watch.chars + tile * FIELD_CHAR_WORDS,
                       chars + tile * FIELD_CHAR_WORDS,
                       FIELD_CHAR_WORDS * sizeof(uint16_t)))
                s_animated[map_id][tile >> 3] |= (uint8_t)(1u << (tile & 7u));
    }
    s_watch.primed = true;
    s_watch.generation = generation;
    s_watch.map_id = map_id;
    memcpy(s_watch.cgram, cgram, sizeof s_watch.cgram);
    memcpy(s_watch.chars, chars, sizeof s_watch.chars);
}

/* Everywhere someone could walk to, and the blocks the lower layer draws
 * there. On open ground that is asked of the party alone: one cell opened
 * inside a house would open the whole of it, which has no walls within. A
 * map of rooms is asked of everyone in the room that is shown, because a
 * room may be shut off from where the party stands by no more than a door. */
static void FindOpenCells(const Lufia2FieldMap *map, int player_x,
                          int player_y) {
    const int wide = map->width, high = map->height;
    unsigned head = 0, tail = 0;
    memset(s_open, 0, (size_t)wide * high);
    memset(s_ground_blocks, 0, sizeof s_ground_blocks);
    if (player_x >= 0 && player_y >= 0 && player_x < wide &&
        player_y < high) {
        s_open[player_y * wide + player_x] = 1;
        s_queue[tail++] = (uint16_t)(player_y * wide + player_x);
    }
    /* Where the party is in none of the rooms the game hides nothing, but
     * their outlines are still on the map. (Map CD has one stray mark.) */
    s_map_rooms = false;
    unsigned marks = 0;
    for (int y = 0; y < high && !s_map_rooms; y++)
        for (int x = 0; x < wide && !s_map_rooms; x++)
            s_map_rooms = Lufia2FieldMapHidden(x, y) ||
                (Lufia2FieldMapMarked(x, y) && ++marks >= ROOM_MARKS);
    for (int y = 0; s_map_rooms && y < high; y++)
        for (int x = 0; x < wide; x++)
            if (!s_open[y * wide + x] && Lufia2FieldMapOccupied(x, y) &&
                !Lufia2FieldMapHidden(x, y)) {
                s_open[y * wide + x] = 1;
                s_queue[tail++] = (uint16_t)(y * wide + x);
            }
    while (head < tail) {
        const unsigned cell = s_queue[head++];
        const int x = (int)(cell % (unsigned)wide);
        const int y = (int)(cell / (unsigned)wide);
        const struct { int x, y; bool open; } next[4] = {
            {x + 1, y, Lufia2FieldMapOpenRight(x, y)},
            {x - 1, y, Lufia2FieldMapOpenRight(x - 1, y)},
            {x, y + 1, Lufia2FieldMapOpenDown(x, y)},
            {x, y - 1, Lufia2FieldMapOpenDown(x, y - 1)},
        };
        for (unsigned i = 0; i < 4u; i++) {
            if (!next[i].open)
                continue;
            const unsigned to = (unsigned)(next[i].y * wide + next[i].x);
            if (s_open[to])
                continue;
            s_open[to] = 1;
            s_queue[tail++] = (uint16_t)to;
        }
    }
    for (unsigned i = 0; i < tail; i++) {
        const unsigned cell = s_queue[i];
        const int x = (int)(cell % (unsigned)wide);
        const int y = (int)(cell / (unsigned)wide);
        const uint16_t block = Lufia2FieldMapBlock(1, x, y);
        /* Under an overhang the lower layer shows the top of what one walks
         * behind, a roof or a crown, not ground. */
        uint16_t over = 0;
        for (int t = 0; t < 4; t++)
            over |= Lufia2FieldMapTile(0, x * 2 + (t & 1), y * 2 + (t >> 1)) |
                    Lufia2FieldMapTile(1, x * 2 + (t & 1), y * 2 + (t >> 1));
        if (block < FIELD_BLOCKS && !(over & TILE_PRIORITY) &&
            !Lufia2FieldMapHidden(x, y))
            s_ground_blocks[block >> 3] |= (uint8_t)(1u << (block & 7u));
    }
    memset(s_block_cells, 0, sizeof s_block_cells);
    memset(s_wall_tiles, 0, sizeof s_wall_tiles);
    for (int y = 0; y < high; y++)
        for (int x = 0; x < wide; x++) {
            const uint16_t block = Lufia2FieldMapBlock(1, x, y);
            if (block < FIELD_BLOCKS)
                s_block_cells[block]++;
            if (Lufia2FieldMapHidden(x, y))
                continue;
            /* A wall: nobody can stand there, and what the lower layer
             * draws is drawn nowhere that somebody can. */
            if (s_open[y * wide + x] || block >= FIELD_BLOCKS ||
                ((s_ground_blocks[block >> 3] >> (block & 7u)) & 1u))
                continue;
            for (int t = 0; t < 4; t++) {
                const unsigned tile = Lufia2FieldMapTile(
                    0, x * 2 + (t & 1), y * 2 + (t >> 1)) & TILE_NUMBER;
                s_wall_tiles[tile >> 3] |= (uint8_t)(1u << (tile & 7u));
            }
        }
}

static inline unsigned Word(const uint8_t *at) {
    return at[0] | (at[1] << 8);
}

/* The routine's own test of a place against a window, in its own sixteen
 * bits. */
static inline bool InWindow(uint16_t place, uint16_t from, uint16_t to) {
    return (int16_t)(uint16_t)(place - from) >= 0 &&
           (int16_t)(uint16_t)(place - to) < 0;
}

static void PutFieldSprite(Lufia2Hd2dFrame *frame, Lufia2Hd2dSprite sprite,
                           unsigned slot, uint16_t attribute, int x, int y,
                           bool keeps_shadow, int owner, int owner_feet) {
    sprite.x = (int16_t)x;
    sprite.y = (int16_t)y;
    sprite.priority = (uint8_t)((attribute >> 12) & 3u);
    sprite.palette = (uint8_t)((attribute >> 9) & 7u);
    sprite.slot = (uint8_t)slot;
    sprite.flip = (uint8_t)(attribute >> 14);
    sprite.tile = (uint16_t)(attribute & 0x01ffu);
    frame->sprite_keeps_shadow[frame->sprite_count] = keeps_shadow;
    frame->sprite_owner[frame->sprite_count] =
        owner >= 0 ? (uint8_t)(owner + 1) : 0u;
    frame->sprite_owner_feet[frame->sprite_count] = (int16_t)owner_feet;
    frame->sprites[frame->sprite_count++] = sprite;
}

/* A screen the game is done with it fades out, and meanwhile it may cover
 * the layers with blank tiles (map 05's doors, 2026-12-30: from the first
 * step of the fade the upper layer fills up row by row), so that the map no
 * longer explains it. The picture shown goes on fading with the game's
 * brightness then, to black, rather than the game's own presentation coming
 * back for those frames: the tiles of the last frame the map explained,
 * under the same camera, and the sprites as they are. Only while the screen
 * is dimmed or blanked, and the map in the bank is still the one shown. */
enum { FIELD_HOLD_FRAMES = 32, FIELD_HOLD_BRIGHT = 12, FIELD_HOLD_ROOMS = 3,
       FIELD_HOLD_SINKING = 240,
       /* The camera may still follow a step into the door. */
       FIELD_HOLD_PIXELS = 24 };
static struct {
    bool valid;
    uint32_t serial;            /* of the last frame shown, explained or held */
    uint32_t generation;        /* of the map load its map came from */
    unsigned held;
    Lufia2FieldMap map;
    Lufia2Hd2dField field;
    bool holding;               /* while this frame's sprites are decoded */
    bool sinking;               /* the last picture held was of sinking water */
} s_field_shown;

/* Whether a cell lies in a room that is not shown: as the map in the bank
 * says, or, for a picture held, as it said for that picture. The game has
 * gone on to the next room by then (2026-12-30, map 05: the thing in the
 * room behind the door came on, at the top of a screen whose black tiles
 * cover it, and would stand over the held room in 3D). */
static bool CellHidden(int x, int y) {
    const Lufia2Hd2dField *held = &s_field_shown.field;
    if (!s_field_shown.holding || !held->hidden || !held->cells_wide ||
        !held->cells_high)
        return Lufia2FieldMapHidden(x, y);
    const int wide = (int)held->cells_wide, high = (int)held->cells_high;
    x = ((x % wide) + wide) % wide;
    y = ((y % high) + high) % high;
    return held->hidden[y * wide + x] != 0;
}

/* The game keeps the look of its first 40 actors; what comes after them is
 * a thing the party uses (a bomb, whose dark lower half went for a shadow). */
static bool LooksLikeCharacter(const uint8_t *wram, unsigned slot) {
    return slot < 40u &&
           Lufia2Hd2dShadowIsCharacter(wram[WRAM_ACTOR_LOOK + slot]);
}

/* A field's sprites, where they really are. OAM holds nine bits of column
 * and eight of row, which is enough for the PPU's screen and not for a view
 * that reaches past it: a head above the top row and feet below the bottom
 * one are the same number. Each sprite belongs to an actor, and the game
 * knows where on the map every actor stands.
 *
 * Only the actors the game drew this frame are asked. Its routine draws
 * those inside a window one screen high, and an actor anywhere else on the
 * map, a screen further north in the same street, would answer to the same
 * row and carry the sprite off with it. */
static void DecodeFieldSprites(const Ppu *ppu, const uint8_t *wram,
                               const Lufia2FieldMap *map, bool built,
                               Lufia2Hd2dFrame *frame) {
    struct {
        int x, y;
        unsigned order;          /* the routine draws the highest first */
        bool hidden, done;
        unsigned slot;           /* in the game's actor table */
        bool leader;             /* the party's, in the player's slot */
        bool character;          /* its sprite has a foot shadow drawn in */
    } actor[FIELD_ACTORS];
    unsigned actors = 0;
    for (unsigned slot = 0; slot < LUFIA2_HD2D_JUMP_SLOTS; slot++)
        frame->actor_jumps[slot] = wram[WRAM_ACTOR_JUMP + slot] != 0 &&
                                   wram[WRAM_ACTOR_JUMP_KIND + slot] ==
                                       ACTOR_JUMP_KIND;
    /* With the run's list known, whose entries can be in it is as well. */
    const Reach *listed =
        s_reach_staged && s_reach_staged->listed ? s_reach_staged : NULL;

    uint16_t left, right, top, bottom;
    if (s_frame_window.seen) {
        left = s_frame_window.left;
        right = s_frame_window.right;
        top = s_frame_window.top;
        bottom = s_frame_window.bottom;
    } else {
        const unsigned camera_x = wram[WRAM_SPRITE_CAMERA_X] |
                                  (wram[WRAM_SPRITE_CAMERA_X + 1] << 8);
        const unsigned camera_y = wram[WRAM_SPRITE_CAMERA_Y] |
                                  (wram[WRAM_SPRITE_CAMERA_Y + 1] << 8);
        left = (uint16_t)(camera_x + SPRITE_WINDOW_X0 - s_sprite_margin);
        right = (uint16_t)(camera_x + SPRITE_WINDOW_X1 + s_sprite_margin);
        top = (uint16_t)(camera_y + SPRITE_WINDOW_Y0);
        bottom = (uint16_t)(camera_y + SPRITE_WINDOW_Y1);
    }

    for (unsigned slot = 0; slot < FIELD_ACTORS; slot++) {
        const uint8_t draw = wram[WRAM_ACTOR_DRAW + slot];
        if ((wram[WRAM_ACTOR_STATE + slot] & ACTOR_STATE_GONE) ||
            (draw & ACTOR_DRAW_HIDDEN))
            continue;
        const unsigned map_x = wram[WRAM_ACTOR_X + slot * 2u] |
                               (wram[WRAM_ACTOR_X + slot * 2u + 1u] << 8);
        const unsigned map_y = wram[WRAM_ACTOR_Y + slot * 2u] |
                               (wram[WRAM_ACTOR_Y + slot * 2u + 1u] << 8);
        /* The routine's own test, without the town's reach: the actors
         * that let in are known by their entries. The OAM shown may be
         * that of the run before (seen in Elcid's church, 2026-12-29: the
         * priest at the screen's top edge, the camera moving, was nobody's
         * for a frame and drawn where its row wraps, at the bottom), so the
         * window of that run lets an actor in as well. */
        const uint16_t place_x = (uint16_t)(map_x + SPRITE_PLACE_X);
        const uint16_t place_y = (uint16_t)(map_y + SPRITE_PLACE_Y);
        const SpriteWindow *before = &s_frame_window_before;
        if (listed) {
            if (!listed->drawn[slot] || !listed->own[slot])
                continue;
        } else if (!(InWindow(place_x, left, right) &&
              InWindow(place_y, top, bottom)) &&
            !(s_frame_window.seen && before->seen &&
              InWindow(place_x, before->left, before->right) &&
              InWindow(place_y, before->top, before->bottom)))
            continue;
        /* The picture's row y shows map row camera + 1 + y; an actor's
         * place is the top of the tile its feet are in. */
        actor[actors].x = (int)map_x - map->camera_x;
        actor[actors].y = (int)map_y - map->camera_y - 1;
        actor[actors].order = place_y +
                              (draw & ACTOR_DRAW_BEHIND ? 0u : 0x1000u) +
                              (draw & ACTOR_DRAW_BEFORE ? 0x2000u : 0u);
        actor[actors].hidden =
            CellHidden((int)map_x >> 4, (int)map_y >> 4);
        actor[actors].done = false;
        actor[actors].slot = slot;
        actor[actors].leader = slot == 0;
        actor[actors].character =
            LooksLikeCharacter(wram, slot);
        actors++;
    }

    frame->sprite_count = 0;
    int current = -1;
    for (unsigned slot = 0; slot < LUFIA2_HD2D_OAM_SLOTS; slot++) {
        const unsigned index = slot * 2u;
        const uint8_t high = ppu->highOam[index >> 3] >> (index & 7u);
        const unsigned column = (ppu->oam[index] & 0xffu) |
                                ((high & 1u) ? 0x100u : 0u);
        const unsigned row = ppu->oam[index] >> 8;
        Lufia2Hd2dSprite sprite;
        SpriteSize(PPU_objSize(ppu), (high & 2u) != 0,
                   &sprite.width, &sprite.height);
        const uint16_t attribute = ppu->oam[index + 1u];

        /* Where the game parks the entries it does not use. */
        if (column == 0u && row == 0xf0u)
            continue;
        /* Its actor is drawn from the run, below. */
        if (listed && listed->past[slot])
            continue;

        /* Whose it can be: every drawn actor it lies within reach of, the
         * nearest way round both ways. */
        int nearest = -1, apart_nearest = ACTOR_REACH + 1;
        int x = 0, y = 0;
        bool one_place = true;
        struct { int x, y; } place[FIELD_ACTORS];
        for (unsigned i = 0; i < actors; i++) {
            const int dx =
                (int)((column - (unsigned)actor[i].x + 256u) & 511u) - 256;
            const int dy =
                (int)((row - (unsigned)(actor[i].y - 8) + 128u) & 255u) - 128;
            place[i].x = actor[i].x + dx;
            place[i].y = actor[i].y - 8 + dy;
            const int apart = abs(dx) + abs(dy);
            if (apart > ACTOR_REACH) {
                place[i].x = INT16_MIN;
                continue;
            }
            if (nearest >= 0 && (place[i].x != place[nearest].x ||
                                 place[i].y != place[nearest].y))
                one_place = false;
            if (apart < apart_nearest) {
                apart_nearest = apart;
                nearest = (int)i;
            }
        }
        /* Two drawn actors a screen apart, one at its top and one at its
         * bottom, can still answer to the same row. The routine's order
         * settles it: an actor's entries follow one another, and the actors
         * come highest order first. */
        int whose = nearest;
        if (nearest >= 0 && !one_place) {
            if (current >= 0 && place[current].x != INT16_MIN) {
                whose = current;
            } else {
                whose = -1;
                for (unsigned i = 0; i < actors; i++)
                    if (place[i].x != INT16_MIN && !actor[i].done &&
                        (whose < 0 || actor[i].order > actor[whose].order))
                        whose = (int)i;
                if (whose < 0)
                    whose = nearest;
            }
        }
        bool hidden = false, leader = false, tool = false;
        if (whose >= 0) {
            x = place[whose].x;
            y = place[whose].y;
            hidden = actor[whose].hidden;
            leader = actor[whose].leader;
            tool = actor[whose].slot >= 40u;
            if (current >= 0 && current != whose)
                actor[current].done = true;
            current = whose;
        } else {
            /* Nobody's: where the PPU would put it. */
            x = column >= 384u ? (int)column - 512 : (int)column;
            y = (int)row;
            if (y >= LUFIA2_HD2D_HEIGHT) {
                if (y + sprite.height <= 256)
                    continue;
                y -= 256;
            }
        }
        /* The game itself puts whoever is on its screen there, whatever
         * room they are in, and the black tiles of a room that is not shown
         * cover them; past the screen, only the room that is shown. A town
         * built in 3D has no such tiles, so there one in a room that is not
         * shown is left out wherever it stands: all but the party leader,
         * whom the game shows going out by the door, and what the party
         * uses (the tools' icons fly past the walls). */
        if (hidden && ((built && !leader && !tool) ||
                       x + sprite.width <= 0 || x >= kPpuXPixels ||
                       y + sprite.height <= 0 || y >= LUFIA2_HD2D_HEIGHT))
            continue;
        PutFieldSprite(frame, sprite, slot, attribute, x, y,
                       whose < 0 || !actor[whose].character,
                       whose >= 0 ? (int)actor[whose].slot : -1,
                       whose >= 0 ? actor[whose].y + ACTOR_FEET_ROWS : 0);
    }

    /* The actors past the game's window, where they stand. Behind the
     * game's own, as they would be in OAM, each with its entries in a row
     * of slots of their own. */
    for (unsigned n = 0; n < s_reach_shown_count &&
                         frame->sprite_count < LUFIA2_HD2D_OAM_SLOTS;
         n++) {
        const ReachEntry *entry = &s_reach_shown[n];
        const unsigned at = entry->actor * 2u;
        const int map_x = (int)Word(wram + WRAM_ACTOR_X + at);
        const int map_y = (int)Word(wram + WRAM_ACTOR_Y + at);
        Lufia2Hd2dSprite sprite;
        SpriteSize(PPU_objSize(ppu), false, &sprite.width, &sprite.height);
        /* As above: in a room that is not shown, on the screen only. */
        if (CellHidden(map_x >> 4, map_y >> 4) &&
            ((built && entry->actor != 0) ||
             entry->x + sprite.width <= 0 || entry->x >= kPpuXPixels ||
             entry->y + sprite.height <= 0 || entry->y >= LUFIA2_HD2D_HEIGHT))
            continue;
        PutFieldSprite(frame, sprite, LUFIA2_HD2D_OAM_SLOTS + n,
                       entry->attribute, entry->x, entry->y,
                       !LooksLikeCharacter(wram, entry->actor),
                       (int)entry->actor,
                       map_y - map->camera_y - 1 + ACTOR_FEET_ROWS);
    }
}

/* Is the cell part of a surface the lower layer tiles the map with? */
static bool InTexture(const Lufia2FieldMap *map, int x, int y) {
    const uint16_t block = Lufia2FieldMapBlock(1, x, y);
    return block < FIELD_BLOCKS &&
           (unsigned)s_block_cells[block] * FIELD_TEXTURE_SHARE >=
               (unsigned)map->width * map->height;
}

/* Water a lever moves. The game writes it on the upper layer, in a picture
 * or two, while the lower one takes the walls and floor of the pit; scrolls
 * the upper layer 32 lines down or up, two pictures a line; and puts the
 * map right again. At the start of a rise it lies on the upper layer those
 * 32 lines further down. */
enum { FIELD_WATER_DEEP = 32 };
static struct {
    /* The last picture with the water still: the upper layer's words, their
     * window, and how low the water stood, 0 or FIELD_WATER_DEEP. */
    uint16_t calm[LUFIA2_HD2D_FIELD_MAX_HIGH * LUFIA2_HD2D_FIELD_MAX_WIDE];
    bool known;
    uint8_t map_id;
    int map_x, map_y;
    unsigned wide, high;
    int stood;
    /* The upper layer then where the water comes to lie on it, as `full`. */
    uint16_t before[LUFIA2_HD2D_FIELD_MAX_HIGH * LUFIA2_HD2D_FIELD_MAX_WIDE];
    uint16_t full[LUFIA2_HD2D_FIELD_MAX_HIGH * LUFIA2_HD2D_FIELD_MAX_WIDE];
} s_water;

/* How far below the floor the moving water is, from its layer's scroll. */
static int WaterLow(const Ppu *ppu) {
    const int low = s_water.stood +
                    (int16_t)(uint16_t)(ppu->vScroll[1] - ppu->vScroll[0]);
    return low < 0 ? 0 : low > FIELD_WATER_DEEP ? FIELD_WATER_DEEP : low;
}

/* `sinking`: the game scrolls the water's layer on its own while a lever
 * lets it out or in, at full brightness and for a second or two. */
static bool HoldField(const Ppu *ppu, const uint8_t *wram,
                      Lufia2Hd2dFrame *frame, uint32_t serial,
                      bool sinking) {
    const unsigned most = sinking ? FIELD_HOLD_SINKING : FIELD_HOLD_FRAMES;
    Lufia2FieldMap map;
    if (!s_field_shown.valid || s_field_shown.serial + 1u != serial ||
        s_field_shown.held >= most ||
        s_field_shown.generation != Lufia2MapLoadGeneration() ||
        /* A door's fade starts a picture or two after the map is gone. */
        (!sinking && !PPU_forcedBlank(ppu) && PPU_brightness(ppu) >= 15 &&
         s_field_shown.held >= FIELD_HOLD_BRIGHT) ||
        !Lufia2FieldMapReadUnchecked(ppu, &map) ||
        (!sinking &&
         (abs(map.camera_x - s_field_shown.map.camera_x) > FIELD_HOLD_PIXELS ||
          abs(map.camera_y - s_field_shown.map.camera_y) >
              FIELD_HOLD_PIXELS)) ||
        map.width != s_field_shown.map.width ||
        map.height != s_field_shown.map.height)
        return false;
    /* The scroll is the sinking water's then, not the camera's. */
    if (sinking)
        map = s_field_shown.map;
    s_field_shown.sinking = sinking;
    s_field_shown.serial = serial;
    s_field_shown.held++;
    frame->field = s_field_shown.field;
    const int moved_x = map.camera_x - s_field_shown.map.camera_x;
    const int moved_y = map.camera_y - s_field_shown.map.camera_y;
    frame->field.map_x += moved_x;
    frame->field.map_y += moved_y;
    frame->field.origin_x -= moved_x;
    frame->field.origin_y -= moved_y;
    if (frame->field.water && ppu->vScroll[1] != ppu->vScroll[0])
        s_field_shown.field.water_low = frame->field.water_low =
            WaterLow(ppu);
    s_field_shown.holding = true;
    DecodeFieldSprites(ppu, wram, &map,
                       Lufia2Hd2dTownFor(frame->field.map_id) != NULL, frame);
    s_field_shown.holding = false;
    frame->field.party_x = wram[WRAM_PLAYER_X] | (wram[WRAM_PLAYER_X + 1] << 8);
    frame->field.party_y = wram[WRAM_PLAYER_Y] | (wram[WRAM_PLAYER_Y + 1] << 8);
    return true;
}

/* The map last shown is built in 3D with water that comes and goes. */
static bool Floods(void) {
    const Lufia2Hd2dTown *town = s_field_shown.valid
        ? Lufia2Hd2dTownFor(s_field_shown.field.map_id) : NULL;
    return town && town->flood_count;
}

/* Whether the map shows the floor of a pit at tile x, y, or the wall down to
 * it: what lies there at the height of the floor (a plank) lies on the
 * water, not on the bank. */
static bool OverPit(const Lufia2Hd2dTown *town, int x, int y) {
    const int px = x * 8 + 4, py = y * 8 + 4;
    for (unsigned i = 0; i < town->stand_count; i++) {
        const int16_t *box = town->stands + (size_t)i * 5u;
        if (box[4] < 0 && px >= box[0] && px < box[1] &&
            py >= box[2] + box[4] && py < box[3])
            return true;
    }
    return false;
}

/* Takes moving water off the field's upper layer, which shows what lay there
 * before (over the pit: what the scene was built with), and hands it over on
 * its own (`water`). */
static void FindWater(Lufia2Hd2dField *field) {
    const Lufia2Hd2dTown *town = Lufia2Hd2dTownFor(field->map_id);
    field->water = NULL;
    field->water_low = 0;
    if (!town || !town->flood_count || !town->tile_upper) {
        s_water.known = false;
        return;
    }
    const int x0 = (field->origin_x + field->map_x) / 8;
    const int y0 = (field->origin_y + field->map_y) / 8;
    const size_t tiles = (size_t)field->tiles_wide * field->tiles_high;
    unsigned pit = 0, wet = 0;
    for (size_t at = 0; at < tiles; at++) {
        const int x = x0 + (int)(at % field->tiles_wide);
        const int y = y0 + (int)(at / field->tiles_wide);
        if (x < 0 || y < 0 || !Lufia2Hd2dTownFloods(town, x, y))
            continue;
        pit++;
        wet += s_field_upper[at] !=
               town->tile_upper[(size_t)y * town->tiles_wide + (size_t)x];
    }
    if (wet * 2u <= pit) {
        /* It stands still. Full, once the rock of a pit's wall is gone. */
        const uint16_t *b = town->floods;
        bool full = false;
        for (int y = b[5]; y < b[7]; y++)
            for (int x = b[4]; x < b[6]; x++) {
                const size_t t = (size_t)y * town->tiles_wide + (size_t)x;
                full |= Lufia2FieldMapTile(0, x, y) != town->tile_upper[t] ||
                        Lufia2FieldMapTile(1, x, y) != town->tile_lower[t];
            }
        memcpy(s_water.calm, s_field_upper, tiles * sizeof s_water.calm[0]);
        s_water.known = pit != 0;
        s_water.map_id = field->map_id;
        s_water.map_x = field->map_x;
        s_water.map_y = field->map_y;
        s_water.wide = field->tiles_wide;
        s_water.high = field->tiles_high;
        s_water.stood = full ? 0 : FIELD_WATER_DEEP;
        for (size_t at = 0; at < tiles; at++)
            s_water.before[at] = Lufia2FieldMapTile(
                0, x0 + (int)(at % field->tiles_wide),
                y0 + (int)(at / field->tiles_wide) + s_water.stood / 8);
        return;
    }
    if (!s_water.known || s_water.map_id != field->map_id ||
        s_water.map_x != field->map_x || s_water.map_y != field->map_y ||
        s_water.wide != field->tiles_wide || s_water.high != field->tiles_high)
        return;
    for (size_t at = 0; at < tiles; at++) {
        const int x = x0 + (int)(at % field->tiles_wide);
        const int y = y0 + (int)(at / field->tiles_wide);
        const bool in = x >= 0 && y >= 0 && Lufia2Hd2dTownFloods(town, x, y);
        /* What did not change is no water (a plank on the bank). */
        const int row = y + s_water.stood / 8;
        const uint16_t word = Lufia2FieldMapTile(0, x, row);
        /* Over the pit it lies on the water, and goes down and up with it
         * (the user's raft, 2026-12-30: gone while the water moved). */
        const bool raft =
            in && (word & TILE_NUMBER) && word == s_water.before[at] &&
            row < (int)town->tiles_high &&
            word != town->tile_upper[(size_t)row * town->tiles_wide +
                                     (size_t)x] &&
            OverPit(town, x, y);
        s_water.full[at] =
            in && (raft || word != s_water.before[at]) ? word : 0u;
        s_field_upper[at] =
            in ? town->tile_upper[(size_t)y * town->tiles_wide + (size_t)x]
               : s_water.calm[at];
    }
    field->water = s_water.full;
    field->water_low = s_water.stood;
}

/* Does the map just show or hide other cells than the last picture did,
 * with the screen still lit? On its way to the next room the game clears
 * the marks of the whole map a picture before the fade begins, and every
 * room would flash up: a few pictures tell that from a wall that opens. */
static bool RoomsChanging(const Ppu *ppu, const Lufia2FieldMap *map,
                          uint32_t serial) {
    const Lufia2Hd2dField *was = &s_field_shown.field;
    if (!s_field_shown.valid || s_field_shown.serial + 1u != serial ||
        s_field_shown.held >= FIELD_HOLD_ROOMS ||
        s_field_shown.generation != Lufia2MapLoadGeneration() ||
        PPU_forcedBlank(ppu) || !was->hidden ||
        was->cells_wide != (unsigned)map->width ||
        was->cells_high != (unsigned)map->height)
        return false;
    for (int y = 0; y < map->height; y++)
        for (int x = 0; x < map->width; x++)
            if (!was->hidden[y * map->width + x] != !Lufia2FieldMapHidden(x, y))
                return true;
    return false;
}

/* The map around the picture, or false when this frame is not a plain
 * window on it: a layer that scrolls on its own, a raster effect, or a map
 * that does not explain the screen keeps the game's own presentation. */
/* The map's palette dimmed as a whole, step by step, while the figures stay
 * lit: what the ring menu does behind itself, down to half. How much of the
 * light is left, 1 for no dimming; `base` is the palette from before, and
 * stays so while it lasts. Taken for animation instead it would be drawn
 * into the tiles of the window of a map built in 3D, and be left in them.
 * What turns meanwhile in a row or two (water) is kept as it would be lit.
 * Some colours the menu leaves as they are (a row, half of another: maps 83
 * and A4), and those say nothing of how far it dims. */
static float ReadDimming(const uint16_t *now, uint16_t base[128], bool *dims) {
    enum { FROM = 16, ROWS = 3, TURNING = 2 };
    unsigned was_all = 0, is_all = 0, rows = 0, off_rows = 0;
    bool steps = true, same = true;
    for (unsigned i = FROM; i < 128u; i++) {
        if (!((base[i] ^ now[i]) & 0x7fffu))
            continue;
        rows |= 1u << (i >> 4);
        for (int c = 0; c < 3; c++) {
            const int was = base[i] >> (c * 5) & 31, is = now[i] >> (c * 5) & 31;
            was_all += (unsigned)was;
            is_all += (unsigned)is;
            steps = steps && (is == was || is == was - 1);
        }
    }
    unsigned changed = 0;
    for (unsigned row = 0; row < 8u; row++)
        changed += rows >> row & 1u;
    if (!*dims && (!steps || changed < ROWS))
        return 1.0f;
    if (!was_all || is_all >= was_all)
        return 1.0f;
    const float share = fmaxf((float)is_all / (float)was_all, 1.0f / 64.0f);
    uint16_t lit[128];
    memcpy(lit, base, sizeof lit);
    for (unsigned i = FROM; i < 128u; i++) {
        bool off = false;
        unsigned up = 0;
        if (!((base[i] ^ now[i]) & 0x7fffu))
            continue;
        for (int c = 0; c < 3; c++) {
            const int was = base[i] >> (c * 5) & 31, is = now[i] >> (c * 5) & 31;
            off = off || fabsf((float)was * share - (float)is) > 1.75f;
            const int to = (int)((float)is / share + 0.5f);
            up |= (unsigned)(to > 31 ? 31 : to) << (c * 5);
        }
        if (off) {
            off_rows |= 1u << (i >> 4);
            lit[i] = (uint16_t)up;
        } else {
            same = false;
        }
    }
    unsigned turning = 0;
    for (unsigned row = 0; row < 8u; row++)
        turning += off_rows >> row & 1u;
    if (same || turning > TURNING)
        return 1.0f;
    memcpy(base, lit, sizeof lit);
    *dims = true;
    return share;
}

static bool OpenWater(const Ppu *ppu);

/* The two ways the game flashes the map while the figures stay as they are
 * (user, 2026-12-30: "Flitsen toevoegen zoals in het origineel"): a fixed
 * colour mixed into both layers, dying out (the ruby that turns into a
 * spider, map 2A); and all of the map's palette raised alike (healing, map
 * 19). `calm` gets the palette without it. A mix that stands still is no
 * flash, nor is a palette that comes up step by step, as after a fade. */
static void ReadFlash(const Ppu *ppu, unsigned map_id, uint32_t serial,
                      float flash[4], uint16_t calm[128]) {
    enum { FLASH_FADES = 10, FLASH_ENTERS = 12, FLASH_LASTS = 240,
           FROM = 16, FLASH_COLOURS = 48 };
    static uint16_t base[128];
    static unsigned map = ~0u, fixed;
    static uint32_t mixed, raised;
    static bool raising, dims;
    flash[0] = 1.0f;
    flash[1] = flash[2] = flash[3] = 0.0f;
    if (map != map_id) {
        map = map_id;
        fixed = ppu->fixedColor;
        mixed = serial - FLASH_FADES - 1u;
        raising = dims = false;
        memcpy(base, ppu->cgram, sizeof base);
    }

    /* The palette: how much most colours went up by. Some rows may stay as
     * they are, but of the many that change nearly all go up alike. */
    int up[3] = {0, 0, 0};
    unsigned like = 0, all = 0;
    for (int c = 0; c < 3; c++) {
        unsigned count[32] = {0};
        for (unsigned i = FROM; i < 128u; i++) {
            const int was = base[i] >> (c * 5) & 31;
            const int is = ppu->cgram[i] >> (c * 5) & 31;
            if (is >= was && is < 31)
                count[is - was]++;
        }
        for (int k = 1; k < 32; k++)
            if (count[k] > count[up[c]])
                up[c] = k;
    }
    for (unsigned i = FROM; i < 128u; i++) {
        bool same = true;
        for (int c = 0; same && c < 3; c++) {
            const int to = (base[i] >> (c * 5) & 31) + up[c];
            same = (ppu->cgram[i] >> (c * 5) & 31) == (to > 31 ? 31 : to);
        }
        const bool changed = ((ppu->cgram[i] ^ base[i]) & 0x7fffu) != 0;
        like += same && changed;
        all += changed;
    }
    const bool alike = all >= FLASH_COLOURS && like * 4u >= all * 3u;
    if (!raising && alike && up[0] + up[1] + up[2] >= FLASH_ENTERS) {
        raising = true;
        raised = serial;
    }
    if (raising && (!alike || serial - raised > FLASH_LASTS))
        raising = false;
    if (raising) {
        for (int c = 0; c < 3; c++)
            flash[1 + c] = (float)up[c] / 31.0f;
    } else {
        flash[0] = ReadDimming(ppu->cgram, base, &dims);
        if (flash[0] >= 1.0f) {
            dims = false;
            memcpy(base, ppu->cgram, sizeof base);
        }
    }
    memcpy(calm, base, sizeof base);

    /* The mix, alike all over the picture. */
    const Ppu *line = (const Ppu *)(const void *)Lufia2LineRegisters(
        LUFIA2_HD2D_HEIGHT / 2u);
    if (!line)
        line = ppu;
    if (line->fixedColor != fixed) {
        fixed = line->fixedColor;
        mixed = serial;
    }
    /* At the shrine it is a flash for as long as the water makes way for it,
     * the dark between two of them as well. */
    const bool shrine = OpenWater(line) && (line->cgadsub & 0x03u) == 0x03u;
    /* Taken off instead it is the dark falling over the map (the top of the
     * Ancient Tower, map 55), and that may last. */
    const bool darkens = (line->cgadsub & 0xc3u) == 0x83u;
    if ((!shrine && !darkens && (serial - mixed > FLASH_FADES || !fixed)) ||
        (line->cgadsub & 0x03u) != 0x03u ||
        ((line->cgadsub & 0x80u) && !darkens) || (line->cgwsel & 0x32u))
        return;
    for (unsigned y = 32; y < LUFIA2_HD2D_HEIGHT; y += 32) {
        const Ppu *other = (const Ppu *)(const void *)Lufia2LineRegisters(y);
        if (other && (other->fixedColor != line->fixedColor ||
                      other->cgadsub != line->cgadsub))
            return;
    }
    const float share = line->cgadsub & 0x40u ? 0.5f : 1.0f;
    const float sign = darkens ? -1.0f : 1.0f;
    flash[0] *= share;
    for (int c = 0; c < 3; c++)
        flash[1 + c] = (flash[1 + c] +
                        sign * (float)(fixed >> (c * 5) & 31u) / 31.0f) *
                       share;
}

/* The map's own word for a lower layer that is a far view ($7F:D020): it
 * scrolls at a quarter of the camera's pace. */
static bool HasFarView(const uint8_t *wram) {
    enum { FIELD_LAYERS_WORD = 0x1d020, FAR_VIEW = 0x1102 };
    return Word(wram + FIELD_LAYERS_WORD) == FAR_VIEW;
}

/* Or the third layer is ($7F:D024), as round the towers of Tanbel. */
static bool HasFarThird(const uint8_t *wram) {
    enum { FIELD_THIRD_WORD = 0x1d024, FAR_VIEW = 0x1102 };
    return Word(wram + FIELD_THIRD_WORD) == FAR_VIEW;
}

/* Where that layer has a tile over the map, and its colour:
 * Lufia2Hd2dField's `far_third`. */
static const uint8_t *ReadFarThird(const Ppu *ppu, unsigned width,
                                   int native_x) {
    static uint8_t over[LUFIA2_HD2D_MAX_WIDTH * LUFIA2_HD2D_HEIGHT];
    const unsigned base = PPU_bgTilemapAdr(ppu, 2);
    const unsigned chars = PPU_bgTileAdr(ppu, 2);
    const unsigned wide = PPU_bgTilemapWider(ppu, 2) ? 63u : 31u;
    const unsigned high = PPU_bgTilemapHigher(ppu, 2) ? 63u : 31u;
    for (unsigned y = 0; y < LUFIA2_HD2D_HEIGHT; y++) {
        const Ppu *line = (const Ppu *)(const void *)Lufia2LineRegisters(y);
        if (!line) line = ppu;
        const unsigned ty = ((line->vScroll[2] + y + 1u) >> 3) & high;
        for (unsigned x = 0; x < width; x++) {
            const unsigned tx =
                ((unsigned)((int)line->hScroll[2] + (int)x - native_x) >> 3) &
                wide;
            const unsigned at =
                base + (ty & 31u) * 32u + (tx & 31u) +
                (tx > 31u ? 0x400u : 0u) +
                (ty > 31u ? (wide > 31u ? 0x800u : 0x400u) : 0u);
            const uint16_t word = ppu->vram[at & 0x7fffu];
            unsigned row = (line->vScroll[2] + y + 1u) & 7u;
            unsigned column =
                (unsigned)((int)line->hScroll[2] + (int)x - native_x) & 7u;
            if (word & 0x8000u) row = 7u - row;
            if (word & 0x4000u) column = 7u - column;
            const uint16_t planes =
                ppu->vram[(chars + (word & 0x3ffu) * 8u + row) & 0x7fffu];
            const unsigned colour = (planes >> (7u - column) & 1u) |
                                    (planes >> (15u - column) & 1u) << 1;
            over[y * width + x] = (uint8_t)(
                (PPU_bg3priority(ppu) && (word & 0x2000u) ? 1u : 0u) |
                (colour ? (word >> 10 & 7u) * 4u + colour : 0u) << 1);
        }
    }
    return over;
}

/* The far view over the picture. It is painted a little wider than the
 * game's window ever shows; where a wide picture looks past its edge, it
 * goes on mirrored. */
static void ReadFarView(const Ppu *ppu, Lufia2Hd2dField *field, int native_x) {
    static uint16_t words[LUFIA2_HD2D_FAR_WIDE * LUFIA2_HD2D_FAR_HIGH];
    const int first = (int)ppu->hScroll[1] - native_x;
    const int top = (int)ppu->vScroll[1] + 1;
    const int x0 = (first >> 3) - 1, y0 = (top >> 3) - 1;
    const int inside = ((int)ppu->hScroll[1] >> 3) + 16;
    for (int row = 0; row < LUFIA2_HD2D_FAR_HIGH; row++) {
        const int y = y0 + row;
        int left = inside, right = inside;
        while (left > x0 && left > 0 &&
               (Lufia2FieldMapTile(1, left - 1, y) & TILE_NUMBER))
            left--;
        while (right < x0 + LUFIA2_HD2D_FAR_WIDE &&
               (Lufia2FieldMapTile(1, right + 1, y) & TILE_NUMBER))
            right++;
        for (int col = 0; col < LUFIA2_HD2D_FAR_WIDE; col++) {
            int x = x0 + col;
            const bool past = x < left || x > right;
            if (x < left)
                x = 2 * left - 1 - x;
            else if (x > right)
                x = 2 * right + 1 - x;
            uint16_t word = Lufia2FieldMapTile(1, x, y);
            if (past)
                word ^= 0x4000u;          /* left to right */
            words[row * LUFIA2_HD2D_FAR_WIDE + col] = word;
        }
    }
    field->far = words;
    /* The scroll is the camera's over four, cut to a whole pixel. */
    field->far_x = (float)(first - x0 * 8) +
                   (float)(ppu->hScroll[0] & 3u) * 0.25f;
    field->far_y = (float)(top - y0 * 8) +
                   (float)(ppu->vScroll[0] & 3u) * 0.25f;
}

enum { MAP_SHRINE = 0xcd };

/* The caves under the sea: the upper layer is water, half of the picture;
 * the other half is the lower layer with the sprites, which are on the sub
 * screen only. On map CC they are on the main screen instead, untouched by
 * the water (SpritesDry). At the shrine (maps CD and CE) it is the other way
 * round: the lower layer and the sprites on the main screen, the water on the
 * sub screen, mixed into the lower layer only (OpenWater). During a flash
 * a fixed colour takes its place, and there is no water at all. */
static bool OpenWater(const Ppu *ppu) {
    return (ppu->screenEnabled[0] & 0x13u) == 0x12u &&
           (ppu->screenEnabled[1] & 0x13u) == 0x01u &&
           (((ppu->cgadsub & 0xffu) == 0x42u && (ppu->cgwsel & 0xf2u) == 0x02u) ||
            ((ppu->cgadsub & 0xffu) == 0x53u && !(ppu->cgwsel & 0xf2u)));
}

static bool SpritesDry(const Ppu *ppu) {
    return OpenWater(ppu) || ((ppu->screenEnabled[0] & 0x13u) == 0x13u &&
                              (ppu->screenEnabled[1] & 0x13u) == 0x02u);
}

/* How much of the picture the water is; 0 on any other map. While the map
 * flashes (ReadFlash) it is not mixed: it covers what is under it. */
static float Submerged(const Ppu *ppu) {
    if (OpenWater(ppu))
        return (ppu->cgadsub & 0xffu) == 0x42u ? 0.5f : 0.0f;
    if (SpritesDry(ppu) && (ppu->cgadsub & 0xffu) == 0x53u &&
        !(ppu->cgwsel & 0xf2u))
        return 1.0f;
    return (((ppu->screenEnabled[0] & 0x13u) == 0x03u &&
             (ppu->screenEnabled[1] & 0x13u) == 0x12u) || SpritesDry(ppu)) &&
                   (ppu->cgadsub & 0xffu) == 0x41u &&
                   (ppu->cgwsel & 0xf2u) == 0x02u
               ? 0.5f : 0.0f;
}

static bool CaptureField(const Ppu *ppu, const uint8_t *wram,
                         Lufia2Hd2dFrame *frame, uint32_t serial) {
    static uint8_t shown_map;
    Lufia2Hd2dField *field = &frame->field;
    Lufia2FieldMap map;
    const bool loading = Lufia2MapLoadInProgress() || !wram[WRAM_MAP_ID];
    /* The map's number is that of the next map from the moment a door is
     * touched; the one on the screen is the last one that was loaded. That
     * may be one without a model, which goes no further than this: its fade
     * showed the model of the map before it. */
    if (!loading)
        shown_map = wram[WRAM_MAP_ID];
    /* While the next map comes in, the last one's view stays. */
    const bool far =
        loading ? s_field_shown.valid && s_field_shown.field.far &&
                      s_field_shown.serial + 1u == serial
                : HasFarView(wram) &&
                      Lufia2Hd2dTownFor(wram[WRAM_MAP_ID]) != NULL;
    const bool veil =
        !far && (Submerged(ppu) > 0.0f || OpenWater(ppu)) &&
        Lufia2Hd2dTownFor(loading ? shown_map : wram[WRAM_MAP_ID]) != NULL;
    if ((!far && (ppu->hScroll[1] != ppu->hScroll[0] ||
                  ppu->vScroll[1] != ppu->vScroll[0])) ||
        (!veil && (ppu->screenEnabled[0] & 0x13u) != 0x13u)) {
        /* Water that sinks: one layer goes down, nothing else is off. */
        return ppu->hScroll[1] == ppu->hScroll[0] &&
               (ppu->screenEnabled[0] & 0x13u) == 0x13u && Floods() &&
               HoldField(ppu, wram, frame, serial, true);
    }
    for (unsigned y = 0; y < LUFIA2_HD2D_HEIGHT; y++) {
        const Ppu *line = (const Ppu *)(const void *)Lufia2LineRegisters(y);
        if (line && (line->hScroll[0] != ppu->hScroll[0] ||
                     line->vScroll[0] != ppu->vScroll[0] ||
                     line->hScroll[1] != ppu->hScroll[1] ||
                     line->vScroll[1] != ppu->vScroll[1] ||
                     PPU_mode(line) != 1))
            return false;
    }
    if (!Lufia2FieldMapRead(ppu, &map))
        return HoldField(ppu, wram, frame, serial, s_field_shown.sinking);
    if (RoomsChanging(ppu, &map, serial) &&
        HoldField(ppu, wram, frame, serial, false))
        return true;

    const uint8_t map_id = shown_map;
    uint16_t calm[128];
    ReadFlash(ppu, map_id, serial, field->flash, calm);
    WatchAnimation(ppu, calm, map_id);
    FindOpenCells(&map,
                  (wram[WRAM_PLAYER_X] | (wram[WRAM_PLAYER_X + 1] << 8)) / 16,
                  (wram[WRAM_PLAYER_Y] | (wram[WRAM_PLAYER_Y + 1] << 8)) / 16);
    DecodeFieldSprites(ppu, wram, &map, Lufia2Hd2dTownFor(map_id) != NULL,
                       frame);
    field->party_x = wram[WRAM_PLAYER_X] | (wram[WRAM_PLAYER_X + 1] << 8);
    field->party_y = wram[WRAM_PLAYER_Y] | (wram[WRAM_PLAYER_Y + 1] << 8);

    /* Map pixel under the picture's first column and row. */
    const int map_x = map.camera_x - (int)frame->native_x;
    const int map_y = map.camera_y + 1;
    const int tile_x0 = (map_x - FIELD_BESIDE) >> 3;
    const int tile_y0 = (map_y - FIELD_ABOVE) >> 3;
    const int tile_x1 = (map_x + (int)frame->width + FIELD_BESIDE + 7) >> 3;
    const int tile_y1 = (map_y + LUFIA2_HD2D_HEIGHT + FIELD_BELOW + 7) >> 3;
    if (tile_x1 - tile_x0 > LUFIA2_HD2D_FIELD_MAX_WIDE ||
        tile_y1 - tile_y0 > LUFIA2_HD2D_FIELD_MAX_HIGH)
        return false;
    field->tiles_wide = (unsigned)(tile_x1 - tile_x0);
    field->tiles_high = (unsigned)(tile_y1 - tile_y0);
    field->origin_x = tile_x0 * 8 - map_x;
    field->origin_y = tile_y0 * 8 - map_y;
    field->map_x = map_x;
    field->map_y = map_y;

    const uint16_t upper_base = (uint16_t)PPU_bgTilemapAdr(ppu, 0);
    const uint16_t lower_base = (uint16_t)PPU_bgTilemapAdr(ppu, 1);
    for (int ty = tile_y0; ty < tile_y1; ty++) {
        for (int tx = tile_x0; tx < tile_x1; tx++) {
            const size_t at = (size_t)(ty - tile_y0) * field->tiles_wide +
                              (size_t)(tx - tile_x0);
            const int screen_x = tx * 8 - map.camera_x;
            const int screen_y = ty * 8 - map_y;
            if (!far && screen_x >= FIELD_SAFE_X0 && screen_x + 8 <= FIELD_SAFE_X1 &&
                screen_y >= FIELD_SAFE_Y0 && screen_y + 8 <= FIELD_SAFE_Y1) {
                const unsigned ring = (((unsigned)ty & 31u) << 5) |
                                      ((unsigned)tx & 31u);
                s_field_upper[at] = ppu->vram[(upper_base + ring) & 0x7fffu];
                s_field_lower[at] = ppu->vram[(lower_base + ring) & 0x7fffu];
            } else {
                s_field_upper[at] = Lufia2FieldMapTile(0, tx, ty);
                s_field_lower[at] = Lufia2FieldMapTile(1, tx, ty);
            }

            if (veil) {
                /* Its pattern comes back every four tiles; past the map's
                 * edges it goes on. */
                const int wide = map.width * 2, high = map.height * 2;
                int x = tx < 0 ? tx & 3
                        : tx < wide ? tx : wide - 4 + ((tx - wide) & 3);
                const int y = ty < 0 ? ty & 3
                              : ty < high ? ty : high - 4 + ((ty - high) & 3);
                /* The shrine keeps the bridge that appears later in the
                 * corner of its own map, three cells by five, with a hole in
                 * the water: water as on the other side there. So too
                 * behind the shrine, which stands at the map's edge. */
                if (OpenWater(ppu) && map_id == MAP_SHRINE &&
                    (ty < 0 || (x < 6 && y < 10)))
                    x = wide - 4 + ((x - wide) & 3);
                /* No water over a cell that is not shown (the rock round the
                 * room of map CC): the game has it empty there, not the
                 * black that Lufia2FieldMapTile gives it. */
                s_field_veil[at] =
                    Lufia2FieldMapHidden(x >> 1, y >> 1) ? 0
                    : x == tx && y == ty ? s_field_upper[at]
                                         : Lufia2FieldMapTile(0, x, y);
                s_field_upper[at] = 0;
            }

            const int cell_x = tx >> 1, cell_y = ty >> 1;
            const bool inside = cell_x >= 0 && cell_y >= 0 &&
                                cell_x < map.width && cell_y < map.height;
            const uint16_t block = Lufia2FieldMapBlock(1, cell_x, cell_y);
            const unsigned tile = s_field_lower[at] & TILE_NUMBER;
            uint8_t facts = 0;
            if (inside && s_open[cell_y * map.width + cell_x])
                facts |= LUFIA2_HD2D_TILE_OPEN;
            if (Lufia2FieldMapHidden(cell_x, cell_y))
                facts |= LUFIA2_HD2D_TILE_HIDDEN;
            if (block < FIELD_BLOCKS &&
                (s_ground_blocks[block >> 3] >> (block & 7u)) & 1u)
                facts |= LUFIA2_HD2D_TILE_GROUND;
            if (inside && InTexture(&map, cell_x, cell_y))
                facts |= LUFIA2_HD2D_TILE_TEXTURE;
            if (Lufia2FieldMapOpenDown(cell_x, cell_y))
                facts |= LUFIA2_HD2D_TILE_THROUGH;
            {
                const unsigned over = s_field_upper[at] & TILE_NUMBER;
                if ((s_wall_tiles[over >> 3] >> (over & 7u)) & 1u)
                    facts |= LUFIA2_HD2D_TILE_WALL;
            }
            if (((s_cycled_rows[map_id] >> ((s_field_lower[at] >> 10) & 7u)) &
                 1u) ||
                ((s_animated[map_id][tile >> 3] >> (tile & 7u)) & 1u))
                facts |= LUFIA2_HD2D_TILE_LIQUID;
            s_field_facts[at] = facts;
        }
    }

    memcpy(field->cgram, ppu->cgram, sizeof field->cgram);
    if (Lufia2Hd2dTownFor(map_id))
        memcpy(field->cgram, calm, sizeof calm);
    field->lower = s_field_lower;
    field->upper = s_field_upper;
    field->veil = veil ? s_field_veil : NULL;
    field->veil_share = Submerged(ppu);
    field->sprites_dry = veil && SpritesDry(ppu);
    field->open_water = veil && OpenWater(ppu);
    field->facts = s_field_facts;
    field->lower_chars = (uint16_t)(((ppu->bgTileAdr >> 4) & 15u) << 12);
    field->upper_chars = (uint16_t)((ppu->bgTileAdr & 15u) << 12);
    field->map_id = map_id;
    /* No daylight comes down to a cave under the sea. */
    field->rooms = s_map_rooms || veil;
    if (field->rooms) {
        for (int y = 0; y < map.height; y++)
            for (int x = 0; x < map.width; x++)
                s_field_hidden[y * map.width + x] =
                    Lufia2FieldMapHidden(x, y) ? 1u : 0u;
        field->hidden = s_field_hidden;
        field->cells_wide = map.width;
        field->cells_high = map.height;
    }
    if (far)
        ReadFarView(ppu, field, (int)frame->native_x);
    if (!far && HasFarThird(wram) && Lufia2Hd2dTownFor(map_id) != NULL)
        field->far_third =
            ReadFarThird(ppu, frame->width, (int)frame->native_x);
    FindWater(field);
    s_field_shown.valid = true;
    s_field_shown.serial = serial;
    s_field_shown.generation = Lufia2MapLoadGeneration();
    s_field_shown.held = 0;
    s_field_shown.sinking = false;
    s_field_shown.map = map;
    s_field_shown.field = *field;
    return true;
}

/* ---- actors past the game's window (Reach) ------------------------- */

static uint8_t BusByte(uint8_t bank, uint16_t address) {
    if (bank == 0x7eu || bank == 0x7fu)
        return g_ram[Lufia2RamAddress((uint32_t)(bank & 1u) << 16 | address)];
    if ((bank & 0x40u) == 0 && address < 0x2000u)
        return g_ram[Lufia2RamAddress(address)];
    if (address & 0x8000u)
        return g_rom[(((uint32_t)bank << 16 | address) >> 1 & 0x3f8000u) |
                     (address & 0x7fffu)];
    return 0;
}

/* VRAM in sixteen-word characters, a bit each. */
typedef struct CharsUsed {
    uint8_t bit[0x8000u / 16u / 8u];
} CharsUsed;

static inline unsigned CharUnit(unsigned word) {
    return (word & 0x7fffu) >> 4;
}

static bool CharsMark(CharsUsed *used, const uint16_t chars[2],
                      uint16_t attribute, unsigned width, unsigned height,
                      bool mark) {
    const unsigned base = chars[(attribute >> 8) & 1u];
    for (unsigned ty = 0; ty < height / 8u; ty++)
        for (unsigned tx = 0; tx < width / 8u; tx++) {
            const unsigned tile = ((attribute + tx) & 0x0fu) |
                                  ((((attribute & 0xffu) >> 4) + ty) & 0x0fu)
                                      << 4;
            const unsigned unit = CharUnit(base + tile * 16u);
            if (!mark && (used->bit[unit >> 3] >> (unit & 7u) & 1u))
                return true;
            if (mark)
                used->bit[unit >> 3] |= (uint8_t)(1u << (unit & 7u));
        }
    return false;
}

static bool UploadMark(CharsUsed *used, const ReachUpload *upload,
                       bool mark) {
    for (unsigned half = 0; half < 2u; half++)
        for (unsigned word = 0; word < upload->bytes / 2u; word += 16u) {
            const unsigned unit = CharUnit(upload->vram + half * 0x100u + word);
            if (!mark && (used->bit[unit >> 3] >> (unit & 7u) & 1u))
                return true;
            if (mark)
                used->bit[unit >> 3] |= (uint8_t)(1u << (unit & 7u));
        }
    return false;
}

/* Does the PPU hold the entries as that run left them: all, or at least
 * those it listed (something else may have put its own behind them)? */
static bool OamIsOf(const Ppu *ppu, const Reach *reach, bool all) {
    const unsigned end = all ? LUFIA2_HD2D_OAM_SLOTS : reach->end;
    return reach->valid && reach->generation == Lufia2MapLoadGeneration() &&
           end > REACH_ENTRY_FIRST &&
           memcmp(ppu->oam + 2u * REACH_ENTRY_FIRST,
                  reach->oam + 2u * REACH_ENTRY_FIRST,
                  (end - REACH_ENTRY_FIRST) * 2u * sizeof reach->oam[0]) == 0;
}

/* Which of the actors past the window are drawn this frame, and the
 * frames VRAM lacks for them, into the staged copy (s_vram) only. Not one
 * whose picture would come from characters something the PPU shows is
 * drawn from: VRAM would not hold its picture then, or it would take that
 * picture away. */
static void StageReach(const Ppu *ppu) {
    const Reach *const run[2] = {&s_frame_reach, &s_frame_reach_before};
    const Reach *reach = NULL;
    for (unsigned i = 0; i < 4u && !reach; i++)
        if (OamIsOf(ppu, run[i & 1u], i < 2u))
            reach = run[i & 1u];
    s_reach_staged = reach;
    if (!reach || !reach->count)
        return;
    static CharsUsed used;
    memset(&used, 0, sizeof used);
    for (unsigned slot = 0; slot < LUFIA2_HD2D_OAM_SLOTS; slot++) {
        const unsigned index = slot * 2u;
        const unsigned row = ppu->oam[index] >> 8;
        const uint8_t high = ppu->highOam[index >> 3] >> (index & 7u);
        if ((ppu->oam[index] & 0xffu) == 0u && !(high & 1u) && row == 0xf0u)
            continue;
        if (reach->listed && reach->past[slot])
            continue;
        uint8_t width, height;
        SpriteSize(PPU_objSize(ppu), (high & 2u) != 0, &width, &height);
        CharsMark(&used, s_frame.sprite_chars, ppu->oam[index + 1u], width,
                  height, true);
    }
    uint8_t width, height;
    SpriteSize(PPU_objSize(ppu), false, &width, &height);
    /* Those the PPU has listed too are drawn from the characters it would
     * draw them from, shared or not (objects may share a picture). */
    bool keep[REACH_ACTORS], shown[REACH_ACTORS];
    for (unsigned a = 0; a < REACH_ACTORS; a++) {
        shown[a] = reach->drawn[a] && reach->listed && !reach->own[a];
        keep[a] = shown[a] ||
                  (!reach->drawn[a] &&
                   (!reach->upload[a].wanted || reach->upload[a].known));
    }
    /* Those whose frame VRAM holds: not over what the PPU shows. */
    for (unsigned n = 0; n < reach->count; n++) {
        const ReachEntry *entry = &reach->entry[n];
        if (keep[entry->actor] && !shown[entry->actor] &&
            !reach->upload[entry->actor].wanted &&
            CharsMark(&used, s_frame.sprite_chars, entry->attribute, width,
                      height, false))
            keep[entry->actor] = false;
    }
    for (unsigned n = 0; n < reach->count; n++) {
        const ReachEntry *entry = &reach->entry[n];
        if (keep[entry->actor] && !reach->upload[entry->actor].wanted)
            CharsMark(&used, s_frame.sprite_chars, entry->attribute, width,
                      height, true);
    }
    /* Those whose frame is to be loaded, as the game's NMI would ($83:A070:
     * two halves, the second 0x100 words on). */
    for (unsigned a = 0; a < REACH_ACTORS; a++) {
        const ReachUpload *upload = &reach->upload[a];
        if (!keep[a] || !upload->wanted || !upload->known)
            continue;
        if (UploadMark(&used, upload, false)) {
            keep[a] = shown[a];
            continue;
        }
        UploadMark(&used, upload, true);
        const uint8_t bank = (uint8_t)(upload->source >> 16);
        for (unsigned half = 0; half < 2u; half++) {
            const uint16_t from =
                (uint16_t)(upload->source + half * upload->bytes);
            for (unsigned i = 0; i < upload->bytes / 2u; i++)
                s_vram[(upload->vram + half * 0x100u + i) & 0x7fffu] =
                    (uint16_t)(BusByte(bank, (uint16_t)(from + 2u * i)) |
                               BusByte(bank, (uint16_t)(from + 2u * i + 1u))
                                   << 8);
        }
    }
    for (unsigned n = 0; n < reach->count; n++)
        if (keep[reach->entry[n].actor])
            s_reach_shown[s_reach_shown_count++] = reach->entry[n];
}

/* Where the map stood in its last picture. */
static unsigned s_map_scroll[3];

/* On its way into a battle the game puts its sprites into the map's layers,
 * lets every line of those wave and fades them out (user, 2026-12-30: "bij
 * transitie van map naar combat zie ik in de animatie heel kort de
 * 2D-wereld"). The last picture of the map stays, and waves and fades as
 * the game's does. */
static bool HoldForBattle(const Ppu *ppu, uint32_t serial) {
    enum { STILL = 8 };          /* pictures before it begins to wave */
    static unsigned still;
    if (!s_valid || s_frame.kind != LUFIA2_HD2D_MAP ||
        s_frame.serial + 1u != serial || PPU_forcedBlank(ppu) ||
        s_field_shown.generation != Lufia2MapLoadGeneration() ||
        ppu->vScroll[0] != s_map_scroll[1] ||
        ppu->vScroll[1] != s_map_scroll[2])
        return false;
    /* First without its sprites, in their mode; then in Mode 2. */
    if (!s_frame.waved)
        still = 0;
    if (PPU_mode(ppu) != 2 &&
        (PPU_mode(ppu) != 1 || (ppu->screenEnabled[0] & 0x10u) ||
         (ppu->screenEnabled[0] & 3u) != 3u || still++ >= STILL))
        return false;
    for (unsigned y = 0; y < LUFIA2_HD2D_HEIGHT; y++) {
        const Ppu *line = (const Ppu *)(const void *)Lufia2LineRegisters(y);
        if (!line)
            line = ppu;
        s_frame.wave[y] =
            (int16_t)((int)((line->hScroll[0] - s_map_scroll[0] + 512u) & 1023u) - 512);
    }
    s_frame.waved = true;
    s_frame.serial = serial;
    s_frame.brightness = (uint8_t)PPU_brightness(ppu);
    return true;
}

void Lufia2Hd2dEndFrame(Ppu *ppu, const uint8_t *wram, const uint8_t *flat,
                       uint32_t serial) {
    /* From the moment a door is touched this is the next map's number: its
     * 3D scene is made ready while the game fades out. */
    if (wram && Lufia2Hd2dEnabled(LUFIA2_HD2D_MAP))
        Lufia2Hd2dTownAhead(wram[WRAM_MAP_ID]);
    /* The window belongs to the guest frame that has just run. */
    s_frame_window_before = s_frame_window;
    s_frame_window = s_sprite_window;
    s_sprite_window.seen = false;
    s_reach_shown_count = 0;
    s_reach_staged = NULL;
    /* A frame the routine did not run in still shows the list of its last
     * run: the game stops running it as soon as a door is touched, and the
     * screen fades out over that list. */
    if (s_reach_done) {
        s_frame_reach_before = s_frame_reach;
        s_frame_reach = s_reach;
        s_reach_done = false;
    }
    if (!s_armed && ppu && HoldForBattle(ppu, serial))
        return;
    if (!s_armed || !ppu || !flat) {
        s_armed = false;
        s_valid = false;
        s_sprite_margin = 0;
        s_reach_beside = s_reach_above = s_reach_below = 0;
        return;
    }
    s_armed = false;
    s_frame.waved = false;
    PpuClearOverlayCaptures(ppu);
    PpuClearOverlayBindings(ppu);
    memset(&s_frame.plane, 0, sizeof s_frame.plane);
    memset(&s_frame.field, 0, sizeof s_frame.field);
    DecodeSprites(ppu, &s_frame);
    memcpy(s_vram, ppu->vram, sizeof s_vram);
    s_frame.vram = s_vram;
    {
        /* By the end of the frame the registers may already be set up for
         * the next; the middle of the picture was drawn with these. */
        const Ppu *line = (const Ppu *)(const void *)Lufia2LineRegisters(
            LUFIA2_HD2D_HEIGHT / 2u);
        if (!line)
            line = ppu;
        s_frame.sprite_chars[0] = (uint16_t)PPU_objTileAdr1(line);
        s_frame.sprite_chars[1] = (uint16_t)(PPU_objTileAdr2(line) & 0x7fffu);
    }
    if (s_frame.kind == LUFIA2_HD2D_MAP && wram)
        StageReach(ppu);
    memcpy(s_frame.sprite_cgram, ppu->cgram + 128, sizeof s_frame.sprite_cgram);
    if ((s_frame.kind == LUFIA2_HD2D_WORLD_MAP && !CapturePlane(&s_frame)) ||
        (s_frame.kind == LUFIA2_HD2D_MAP &&
         !CaptureField(ppu, wram, &s_frame, serial))) {
        s_valid = false;
        s_sprite_margin = 0;
        s_reach_beside = s_reach_above = s_reach_below = 0;
        return;
    }
    /* The next frame the game makes is for a view this wide, and in a town
     * built in 3D, or the rooms of one, for its camera's: a room taller or
     * wider than the screen shows more of itself to that camera too, and
     * whoever stands in a room that is not shown is left out of the scene
     * (DecodeFieldSprites). The actors past the game's window are drawn
     * without it (Reach). */
    s_sprite_margin = s_frame.kind == LUFIA2_HD2D_MAP
                          ? s_frame.native_x + SPRITE_MARGIN : 0u;
    {
        const bool town = s_frame.kind == LUFIA2_HD2D_MAP &&
                          Lufia2Hd2dTownFor(s_frame.field.map_id) != NULL;
        /* Never less than the widescreen pass: of those it lists past the
         * game's window the run is to have the entries. */
        s_reach_beside = s_frame.native_x +
                         (town ? LUFIA2_HD2D_TOWN_BESIDE : WIDE_PASS_BESIDE);
        s_reach_above = town ? LUFIA2_HD2D_TOWN_ABOVE : WIDE_PASS_ABOVE_BELOW;
        s_reach_below = WIDE_PASS_ABOVE_BELOW;
    }

    for (unsigned i = 0; i < LUFIA2_HD2D_LAYERS; i++)
        s_frame.layer[i] = s_surface[i];
    /* The host goes on to compose margins and its own UI into the PPU
     * buffer; the split below needs the frame exactly as the PPU left it. */
    memcpy(s_flat, flat, (size_t)s_frame.width * s_frame.height * 4u);
    s_frame.flat = s_flat;
    s_frame.serial = serial;
    s_map_scroll[0] = ppu->hScroll[0];
    s_map_scroll[1] = ppu->vScroll[0];
    s_map_scroll[2] = ppu->vScroll[1];
    s_frame.brightness =
        PPU_forcedBlank(ppu) ? 0u : (uint8_t)PPU_brightness(ppu);

    const uint16_t colour = ppu->cgram[0];
    const unsigned r = ppu->brightnessMult[colour & 0x1fu];
    const unsigned g = ppu->brightnessMult[(colour >> 5) & 0x1fu];
    const unsigned b = ppu->brightnessMult[(colour >> 10) & 0x1fu];
    s_frame.backdrop = 0xff000000u | (r << 16) | (g << 8) | b;

    /* HDMA rewrites the layer enables and colour math down the screen, so
     * the state of the last line says nothing about the rest. */
    for (unsigned y = 0; y < LUFIA2_HD2D_HEIGHT; y++) {
        const Ppu *line = (const Ppu *)(const void *)Lufia2LineRegisters(y);
        if (!line)
            line = ppu;
        s_frame.lines[y].main_enable = line->screenEnabled[0];
        s_frame.lines[y].sub_enable = line->screenEnabled[1];
        s_frame.lines[y].cgwsel = line->cgwsel;
        s_frame.lines[y].cgadsub = line->cgadsub;
    }

    /* The battle records keep their last values outside Battle. */
    DecodeEnemies(s_frame.kind == LUFIA2_HD2D_BATTLE ? wram : NULL,
                  &s_frame);

    /* A battle shows its fighters a moment before it draws its panels. */
    if (s_frame.kind != LUFIA2_HD2D_BATTLE || !s_valid)
        s_battle_opened = false;
    if (s_frame.kind == LUFIA2_HD2D_BATTLE && !s_battle_opened) {
        const size_t pixels = (size_t)s_frame.width * s_frame.height;
        const uint32_t *bg2 = s_surface[LUFIA2_HD2D_BG2];
        const uint32_t *bg3 = s_surface[LUFIA2_HD2D_BG3];
        for (size_t i = 0; i < pixels && !s_battle_opened; i++)
            s_battle_opened =
                (bg3[i] >> 24) ||
                (!s_frame.enemies_on_bg2 && (bg2[i] >> 24));
    }
    s_frame.battle_opening =
        s_frame.kind == LUFIA2_HD2D_BATTLE && !s_battle_opened;
    s_valid = true;
}

/* ---- the game's sprite window -------------------------------------- */

/* The game's own routine, run over a copy of WRAM (see Reach). Reads and
 * writes go to the copy, the game data and a multiplier of its own; while
 * the routine sorts its actors, its window reads as the view's. What it
 * gives each actor, and where it put that actor's corner, is noted as it
 * goes. */
static uint8_t s_sandbox[0x20000];
typedef struct Sandbox {
    unsigned page;
    bool sorting, armed;
    uint8_t factor;
    uint16_t product;
    unsigned placed;
    struct { uint8_t actor, first, next; uint16_t x, y; } place[REACH_ACTORS];
} Sandbox;

static uint8_t *SandboxRam(uint32_t address) {
    const uint32_t bank = address >> 16;
    if (bank == 0x7eu || bank == 0x7fu)
        return &s_sandbox[Lufia2RamAddress(address & 0x1ffffu)];
    return (bank & 0x40u) == 0 && (address & 0xffffu) < 0x2000u
               ? &s_sandbox[Lufia2RamAddress(address & 0x1fffu)]
               : NULL;
}

static uint8_t SandboxRead(void *context, uint32_t address) {
    const Sandbox *box = context;
    if (box->sorting && address >= box->page + SPRITE_WINDOW_LEFT &&
        address <= box->page + SPRITE_WINDOW_BOTTOM + 1u) {
        const unsigned at = address - box->page - SPRITE_WINDOW_LEFT;
        uint16_t value = (uint16_t)Word(s_sandbox + box->page +
                                        SPRITE_WINDOW_LEFT + (at & ~1u));
        switch (at >> 1) {
        case 0: value = (uint16_t)(value - s_reach_beside); break;
        case 1: value = (uint16_t)(value + s_reach_beside); break;
        case 2: value = (uint16_t)(value - s_reach_above); break;
        default: value = (uint16_t)(value + s_reach_below); break;
        }
        return (uint8_t)(at & 1u ? value >> 8 : value);
    }
    const uint8_t *ram = SandboxRam(address);
    if (ram)
        return *ram;
    if (address & 0x8000u)
        return g_rom[(address >> 1 & 0x3f8000u) | (address & 0x7fffu)];
    switch (address & 0xffffu) {
    case 0x4216: return (uint8_t)box->product;
    case 0x4217: return (uint8_t)(box->product >> 8);
    default: return 0;
    }
}

static void SandboxWrite(void *context, uint32_t address, uint8_t value) {
    Sandbox *box = context;
    uint8_t *ram = SandboxRam(address);
    if (ram)
        *ram = value;
    else if ((address & 0xffffu) == 0x4202u)
        box->factor = value;
    else if ((address & 0xffffu) == 0x4203u)
        box->product = (uint16_t)(box->factor * value);
    if (address == box->page + REACH_DP_COUNT) {
        box->sorting = false;
    } else if (address == box->page + SPRITE_DP_FIRST) {
        box->armed = true;
    } else if (address == box->page + SPRITE_DP_NEXT && box->armed &&
               box->placed < REACH_ACTORS) {
        /* LDA $5F, STA $94, CLC, ADC $ABF4,Y, STA $5F: the actor's
         * entries, its corner set a moment before. */
        const uint8_t *dp = s_sandbox + box->page;
        box->armed = false;
        box->place[box->placed].actor = dp[SPRITE_DP_ACTOR];
        box->place[box->placed].first = dp[SPRITE_DP_FIRST];
        box->place[box->placed].next = value;
        box->place[box->placed].x = (uint16_t)Word(dp + SPRITE_DP_X);
        box->place[box->placed].y = (uint16_t)Word(dp + SPRITE_DP_Y);
        box->placed++;
    }
}

/* Where the game data has the frame an actor is to show, as the game's
 * own routine queues it ($83:AAE5, or $83:FCD1 for an object), and whether
 * VRAM still lacks it. */
static ReachUpload ReachFrame(const Lufia2Memory *memory,
                              const Lufia2CpuState *base, unsigned page,
                              unsigned actor) {
    ReachUpload upload = {false, false, 0, 0, 0};
    const bool object = actor >= REACH_FIRST_OBJECT;
    unsigned whose = actor;
    if (object) {
        const uint8_t link = g_ram[REACH_OBJECT_LINK + actor];
        if (link != 0xffu)
            whose = link + REACH_FIRST_OBJECT;
        if (whose >= REACH_ACTORS)
            return upload;
        upload.wanted = (g_ram[WRAM_ACTOR_STATE + whose] & REACH_RELOAD) != 0;
    } else {
        upload.wanted =
            g_ram[REACH_FRAME + actor] != g_ram[REACH_FRAME_LOADED + actor];
    }
    if (!upload.wanted)
        return upload;
    uint8_t *dp = s_sandbox + page;
    dp[SPRITE_DP_ACTOR] = (uint8_t)whose;
    dp[SPRITE_DP_ACTOR + 1] = 0;
    dp[SPRITE_DP_ACTOR + 2] = (uint8_t)(whose * 2u);
    dp[SPRITE_DP_ACTOR + 3] = 0;
    dp[REACH_DP_RECORD] = (uint8_t)(whose * 3u);
    dp[REACH_DP_RECORD + 1] = 0;
    dp[REACH_DP_RECORD + 2] = 0;
    s_sandbox[REACH_UPLOAD_CURSOR] = 0;
    s_sandbox[REACH_UPLOAD_CURSOR + 1] = 0;
    s_sandbox[REACH_UPLOAD_SOURCE] = 0;
    s_sandbox[REACH_UPLOAD_SOURCE + 1] = 0;
    Lufia2CpuState state = *base;
    state.accumulator_is_8_bit = 1;
    state.index_is_8_bit = 1;
    state.program_bank = 0x83;
    state.data_bank = 0x83;
    state.decimal = 0;
    state.direct_page = (uint16_t)page;
    const Lufia2ExecutionResult result =
        object ? Lufia2ObjectQueueSceneSpriteUpload(memory, &state)
               : Lufia2ActorQueueSceneSpriteUpload(memory, &state);
    const unsigned source = Word(s_sandbox + REACH_UPLOAD_SOURCE);
    if (result.flow != LUFIA2_EXECUTION_RETURNED ||
        s_sandbox[REACH_UPLOAD_CURSOR] != 2u || !source)
        return upload;
    upload.known = true;
    upload.source = (uint32_t)s_sandbox[REACH_UPLOAD_BANK] << 16 | source;
    upload.vram = (uint16_t)Word(s_sandbox + REACH_UPLOAD_VRAM);
    upload.bytes = (uint16_t)Word(s_sandbox + REACH_UPLOAD_BYTES);
    return upload;
}

static void RunReach(CpuState *cpu, unsigned page) {
    Sandbox box;
    memset(&box, 0, sizeof box);
    box.page = page;
    box.sorting = true;
    const Lufia2Memory memory = {SandboxRead, SandboxWrite, &box, NULL, NULL};
    Lufia2CpuState state;
    memset(&state, 0, sizeof state);
    Lufia2BridgeLoadCpuState(cpu, &state);
    const Lufia2CpuState base = state;
    state.accumulator_is_8_bit = 1;
    state.index_is_8_bit = 1;
    /* The routine's window is the game's own here, not the widescreen
     * pass's, and no row is cut: the entries keep their places. */
    const Lufia2FieldActorVisibility visibility = {
        0, NULL, NULL, 0, LUFIA2_HD2D_OAM_SLOTS};
    memcpy(s_sandbox, g_ram, sizeof s_sandbox);
    const Lufia2ExecutionResult result =
        Lufia2FieldActorSpritesWithVisibility(&memory, &state, &visibility);
    if (result.flow != LUFIA2_EXECUTION_RETURNED)
        return;
    Reach *reach = &s_reach;
    reach->count = 0;
    memset(reach->upload, 0, sizeof reach->upload);
    memset(reach->drawn, 0, sizeof reach->drawn);
    memset(reach->placed, 0, sizeof reach->placed);
    memset(reach->past, 0, sizeof reach->past);
    reach->listed = false;
    for (unsigned a = 0; a < REACH_ACTORS; a++) {
        const uint8_t *window = g_ram + page;
        const uint16_t x = (uint16_t)(Word(g_ram + WRAM_ACTOR_X + a * 2u) +
                                      SPRITE_PLACE_X);
        const uint16_t y = (uint16_t)(Word(g_ram + WRAM_ACTOR_Y + a * 2u) +
                                      SPRITE_PLACE_Y);
        reach->own[a] =
            InWindow(x, (uint16_t)Word(window + SPRITE_WINDOW_LEFT),
                     (uint16_t)Word(window + SPRITE_WINDOW_RIGHT)) &&
            InWindow(y, (uint16_t)Word(window + SPRITE_WINDOW_TOP),
                     (uint16_t)Word(window + SPRITE_WINDOW_BOTTOM));
    }
    for (unsigned i = 0; i < box.placed; i++) {
        const unsigned actor = box.place[i].actor;
        if (actor >= REACH_ACTORS)
            continue;
        const uint16_t x = box.place[i].x, y = box.place[i].y;
        for (unsigned n = box.place[i].first;
             n < box.place[i].next && n < LUFIA2_HD2D_OAM_SLOTS &&
             reach->count < REACH_ENTRIES;
             n++) {
            if (n < REACH_ENTRY_FIRST)
                continue;
            const uint8_t *entry = s_sandbox + REACH_OAM + n * 4u;
            ReachEntry *out = &reach->entry[reach->count++];
            /* Each entry lies 0 or 16 pixels right of and below the
             * corner. */
            out->x = (int16_t)(uint16_t)(x + (uint8_t)(entry[0] - (uint8_t)x));
            out->y = (int16_t)(uint16_t)(y + (uint8_t)(entry[1] - (uint8_t)y));
            out->attribute = (uint16_t)(entry[2] | entry[3] << 8);
            out->actor = (uint8_t)actor;
            reach->placed[actor] = true;
            /* What the widescreen pass parks. */
            if (out->y + 16 <= 0 || out->y >= LUFIA2_HD2D_HEIGHT)
                reach->own[actor] = false;
        }
        reach->upload[actor] = ReachFrame(&memory, &base, page, actor);
    }
    reach->valid = true;
}

/* The window the routine tests its actors against, read as it starts its
 * walk over them; nothing is written. HD-2D never changes the game: it
 * once widened that window, and the game then went on with actors it
 * would have left alone (their pictures loaded, their flags cleared) and
 * played otherwise (round 11, map 05: a door opened where the game shows
 * a hint). Where the 2D picture is widened, the widescreen pass draws the
 * list again, over the game's, with its own reach; that pass is what the
 * PPU shows, in 2D as in HD-2D, so its window is the one taken. */
static void ObserveSpriteWindow(CpuState *cpu, uint32_t pc24) {
    (void)pc24;
    const unsigned page = cpu->D;
    if (page + SPRITE_WINDOW_BOTTOM + 1u >= 0x2000u)
        return;
    uint16_t x0 = (uint16_t)Word(g_ram + page + SPRITE_WINDOW_LEFT);
    uint16_t x1 = (uint16_t)Word(g_ram + page + SPRITE_WINDOW_RIGHT);
    uint16_t y0 = (uint16_t)Word(g_ram + page + SPRITE_WINDOW_TOP);
    uint16_t y1 = (uint16_t)Word(g_ram + page + SPRITE_WINDOW_BOTTOM);
    if (g_ws_active && Lufia2MapWidescreenIsActive()) {
        const unsigned beside = (unsigned)g_ws_extra + WIDE_PASS_BESIDE;
        x0 = (uint16_t)(x0 - beside);
        x1 = (uint16_t)(x1 + beside);
        y0 = (uint16_t)(y0 - WIDE_PASS_ABOVE_BELOW);
        y1 = (uint16_t)(y1 + WIDE_PASS_ABOVE_BELOW);
    }
    s_sprite_window.seen = true;
    s_sprite_window.page = (uint16_t)page;
    s_sprite_window.left = x0;
    s_sprite_window.right = x1;
    s_sprite_window.top = y0;
    s_sprite_window.bottom = y1;
    s_reach.valid = false;
    /* A map comes on with the list of a run from before its first staged
     * frame, and may fade in over it: that run is for the largest view. */
    if (!s_reach_beside && Lufia2Hd2dEnabled(LUFIA2_HD2D_MAP)) {
        s_reach_beside = (unsigned)g_ws_extra + LUFIA2_HD2D_TOWN_BESIDE;
        s_reach_above = LUFIA2_HD2D_TOWN_ABOVE;
        s_reach_below = WIDE_PASS_ABOVE_BELOW;
    }
    if (s_reach_beside || s_reach_above || s_reach_below)
        RunReach(cpu, page);
}

/* The list as the PPU will have it is in WRAM: the routine's, or the
 * widescreen pass's over it. Whom it holds, and which entries are whose: it
 * gives its actors, in the order they were sorted, as many entries as their
 * shape has, from entry 16 on, and leaves out one that does not fit
 * (Lufia2FieldActorSpritesWithVisibility). Read here and not at the end of
 * the frame: a map that loads writes over both. */
void Lufia2Hd2dSpritesListed(unsigned page) {
    s_reach_done = true;
    if (!s_reach.valid || page + REACH_DP_COUNT >= 0x2000u)
        return;
    Reach *reach = &s_reach;
    const unsigned listed = g_ram[page + REACH_DP_COUNT];
    unsigned next = REACH_ENTRY_FIRST;
    for (unsigned i = 0; i + 1u < listed && i < 2u * REACH_ACTORS; i += 2u) {
        const unsigned actor = g_ram[REACH_SORTED + i];
        if (actor >= REACH_ACTORS)
            continue;
        const unsigned entries =
            g_rom[SPRITE_SHAPE_ENTRIES_ROM + g_ram[WRAM_ACTOR_SHAPE + actor]];
        if (!entries || entries > 4u ||
            next + entries > LUFIA2_HD2D_OAM_SLOTS)
            continue;
        reach->drawn[actor] = true;
        for (unsigned n = next; n < next + entries; n++)
            reach->past[n] = !reach->own[actor] && reach->placed[actor];
        next += entries;
    }
    for (unsigned i = 0; i < 2u * LUFIA2_HD2D_OAM_SLOTS; i++)
        reach->oam[i] = (uint16_t)Word(g_ram + REACH_OAM + i * 2u);
    reach->generation = Lufia2MapLoadGeneration();
    reach->end = next;
    reach->listed = !listed || g_ram[page + SPRITE_DP_NEXT] == next;
}

void Lufia2Hd2dInstallHooks(void) {
    /* Every release but the Japanese one runs the American program this
     * build assembled, whatever language its data is in: at $83:A279 the
     * routine adds $20 and $130 to the camera for $54 and $56, $10 and $110
     * for $58 and $5A, and $83:A295 is the first instruction of its walk
     * over the actors. The game data holds no code to check that against;
     * the native span of that loop (decomp_bridge/field_oam_parent_span.c)
     * is tied to the same bytes. */
    if (Lufia2ProgramIsJapanese())
        return;
    interp_bridge_set_pre_opcode_hook(SPRITE_WINDOW_PC, ObserveSpriteWindow);
}

/* The game's own window is never widened by HD-2D any more; the widescreen
 * pass draws its list as it does in 2D. */
bool Lufia2Hd2dWidensFieldSprites(void) {
    return false;
}

const Lufia2Hd2dFrame *Lufia2Hd2dCurrent(void) {
    return s_valid ? &s_frame : NULL;
}
