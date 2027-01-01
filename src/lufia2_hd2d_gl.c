#include "lufia2_hd2d_gl.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gl_core_3_1.h"
#include "lufia2_hd2d_town.h"

/* The diorama.
 *
 * The Battle picture is flat, but it was painted as a room: a backdrop that
 * meets a floor, with everyone standing on that floor. The renderer takes it
 * at its word. A reference camera is placed so that the room, seen through
 * it, is exactly the SNES picture; the backdrop and the floor are textured by
 * projecting the picture back out through that camera, and each actor is a
 * billboard standing where its feet touch the floor. With the real camera on
 * the reference one the result is the original frame, pixel for pixel, and
 * every departure from it -- parallax, focus, light -- follows from
 * the same geometry instead of being painted on.
 *
 * Units are picture pixels. The reference camera sits at the origin looking
 * down +Z with its eye level on picture row `horizon`; the floor is the plane
 * y = -EYE and the backdrop the plane z = wall_z, which the floor reaches on
 * picture row `wall_base`.
 *
 * The world map needs no such reading: it already is a ground plane, the
 * Mode 7 plane the game looks straight down on. Here the camera is tilted
 * back from that view about the spot the party stands on, so the land runs
 * off into the distance, and whatever the game draws as a sprite stands up
 * on it. Straight overhead and at the same distance it would show the game's
 * own picture again. */

enum {
    QUAD_FLOATS = 11,
    QUAD_VERTICES = 6,
    MAX_QUADS = LUFIA2_HD2D_MAX_ACTORS,
    BLOOM_LEVELS = 5,
};

static const float kFocal = 256.0f;
static const float kEye = 100.0f;
/* The passes are fill-rate bound and the picture is 224 rows of pixel art:
 * past this many pixels the scene is rendered smaller and scaled up. */
static const float kPixelBudget = 3.0e6f;

/* The battle pictures look down on their floor: the eye level lies well
 * above the top of the frame, on this picture row. */
static const float kHorizon = -42.0f;

/* The air of a place. Colours are linear. */
typedef struct Hd2dAir {
    float fog[3];            /* what distance fades towards */
    float fog_amount;
    float ray[3];            /* light shafts */
    float ray_amount;
    float mote[3];           /* dust, pollen, embers */
    float mote_amount;
} Hd2dAir;

/* Underground: cold haze, pale shafts through the dark. */
static const Hd2dAir kAirCave = {
    {0.035f, 0.060f, 0.120f}, 0.42f, {0.62f, 0.78f, 1.00f}, 0.058f,
    {1.00f, 0.93f, 0.80f}, 1.0f,
};
/* Open sky: distance pales instead of darkening, sunlight is warm. */
static const Hd2dAir kAirOpen = {
    {0.40f, 0.56f, 0.80f}, 0.24f, {1.00f, 0.90f, 0.68f}, 0.055f,
    {1.00f, 0.98f, 0.86f}, 0.55f,
};
/* Built halls: neutral gloom, window light. */
static const Hd2dAir kAirHall = {
    {0.050f, 0.055f, 0.075f}, 0.34f, {1.00f, 0.92f, 0.78f}, 0.060f,
    {1.00f, 0.95f, 0.84f}, 0.75f,
};
/* Lava: red heat haze and drifting embers. */
static const Hd2dAir kAirLava = {
    {0.240f, 0.045f, 0.015f}, 0.36f, {1.00f, 0.50f, 0.22f}, 0.050f,
    {1.00f, 0.52f, 0.16f}, 1.5f,
};

/* The world map: distance pales into the sky's own colour. No shafts and
 * no dust; the weather is in the ground pass. */
static const Hd2dAir kAirWorld = {
    {0.52f, 0.70f, 0.90f}, 0.62f, {1.00f, 0.95f, 0.80f}, 0.0f,
    {1.00f, 1.00f, 1.00f}, 0.0f,
};

/* Daylight over a town: a little haze, pollen in the sun. */
static const Hd2dAir kAirTown = {
    {0.50f, 0.62f, 0.80f}, 0.16f, {1.00f, 0.93f, 0.76f}, 0.0f,
    {1.00f, 0.97f, 0.82f}, 0.30f,
};
/* A town in real 3D: the haze is in its own pass, golden towards the sun;
 * shafts from the sun at the upper left, pollen in the light. */
static const Hd2dAir kAirTown3D = {
    {0.50f, 0.62f, 0.80f}, 0.0f, {1.00f, 0.88f, 0.62f}, 0.045f,
    {1.00f, 0.95f, 0.78f}, 0.35f,
};
/* Inside a house or a cave: no distance to haze over, dust in the light. */
static const Hd2dAir kAirRoom = {
    {0.0f, 0.0f, 0.0f}, 0.0f, {1.00f, 0.90f, 0.72f}, 0.0f,
    {1.00f, 0.90f, 0.70f}, 0.55f,
};
/* The same in a cave, chill; over lava its embers. */
static const Hd2dAir kAirCaveRoom = {
    {0.0f, 0.0f, 0.0f}, 0.0f, {0.70f, 0.84f, 1.00f}, 0.0f,
    {0.80f, 0.90f, 1.00f}, 0.55f,
};
static const Hd2dAir kAirCaveLava = {
    {0.0f, 0.0f, 0.0f}, 0.0f, {1.00f, 0.50f, 0.22f}, 0.0f,
    {1.00f, 0.52f, 0.16f}, 1.2f,
};

/* World-map camera: how far it is tilted back from straight down, where on
 * the picture the party ends up, and the tilt it starts from when the map
 * comes up, which is nearly the game's own view. */
static const float kWorldPitch = 0.733f;         /* 42 degrees */
static const float kWorldFocal = 300.0f;
static const float kWorldFocusRow = 132.0f;
static const float kWorldPartyRow = 118.0f;
/* Picture row the party stands on in a town or a dungeon. */
static const float kFieldPartyRow = 120.0f;
/* A staged field's camera looks along the ground instead of straight at the
 * picture. Where the party stands a row of the map is still a row of the
 * picture; this many rows further north everything would be half as large.
 * The second number leans what stands towards the eye: its top is drawn
 * larger than its foot, as if seen from that much higher up. */
static float kStageReach = 620.0f;
static float kStageLean = 0.10f;
/* How a roof slopes. The maps draw a row up and a row north alike, so a row
 * of roof can be either; this much of it is height and the rest depth. At a
 * half the roof rises to a ridge over the middle of a building as deep as
 * its roof is drawn high; at nothing it lies level. */
static float kStagePitch = 0.5f;
/* A sprite hides behind what stands unless it is at least this many rows
 * in front of its foot line: side by side, the scenery is in front, as in
 * the game. */
static const float kStageBehind = 6.0f;

/* How one battle background is staged. */
typedef struct Hd2dLook {
    float wall_base;         /* picture row where backdrop meets floor */
    const Hd2dAir *air;
    float reflect;           /* floor gloss */
    float relief;            /* emboss from the picture's own luminance */
} Hd2dLook;

/* Indexed by battle background id. Water and lava lie flat, so they belong
 * to the floor; a ship's rail and a panelled wall stand, so they do not.
 * Only dressed stone is given a gloss: earth does not mirror. */
static const Hd2dLook kLooks[] = {
    /* 00 desert          */ {44.0f, &kAirOpen, 0.00f, 0.30f},
    /* 01 dark cavern     */ {90.0f, &kAirCave, 0.00f, 0.40f},
    /* 02 seaside plaza   */ {80.0f, &kAirOpen, 0.07f, 0.30f},
    /* 03 ship deck       */ {128.0f, &kAirOpen, 0.00f, 0.30f},
    /* 04 grassland       */ {50.0f, &kAirOpen, 0.00f, 0.30f},
    /* 05 shrine          */ {64.0f, &kAirHall, 0.20f, 0.35f},
    /* 06 mossy cave      */ {60.0f, &kAirCave, 0.00f, 0.40f},
    /* 07 mountain path   */ {76.0f, &kAirOpen, 0.00f, 0.35f},
    /* 08 throne room     */ {134.0f, &kAirHall, 0.24f, 0.30f},
    /* 09 dark brickwork  */ {58.0f, &kAirHall, 0.05f, 0.40f},
    /* 0A castle hall     */ {64.0f, &kAirHall, 0.16f, 0.35f},
    /* 0B red cave        */ {68.0f, &kAirCave, 0.00f, 0.40f},
    /* 0C brown cave      */ {68.0f, &kAirCave, 0.00f, 0.40f},
    /* 0D cave stream     */ {52.0f, &kAirCave, 0.00f, 0.40f},
    /* 0E purple cave     */ {68.0f, &kAirCave, 0.00f, 0.40f},
    /* 0F waterfall cave  */ {50.0f, &kAirCave, 0.00f, 0.40f},
    /* 10 olive cave      */ {68.0f, &kAirCave, 0.00f, 0.40f},
    /* 11 overgrown cave  */ {68.0f, &kAirCave, 0.00f, 0.40f},
    /* 12 lava cave       */ {60.0f, &kAirLava, 0.00f, 0.40f},
    /* 13 lava cave, rock */ {60.0f, &kAirLava, 0.00f, 0.40f},
    /* 14 autumn cave     */ {68.0f, &kAirCave, 0.00f, 0.40f},
    /* 15 dungeon         */ {64.0f, &kAirHall, 0.05f, 0.40f},
    /* 16 brick tower     */ {66.0f, &kAirHall, 0.05f, 0.35f},
    /* 17 castle hall     */ {64.0f, &kAirHall, 0.16f, 0.35f},
    /* 18 blank           */ {68.0f, &kAirCave, 0.00f, 0.00f},
};

typedef struct Target {
    GLuint framebuffer;
    GLuint texture;
    int width, height;
} Target;

typedef struct Program {
    GLuint id;
} Program;

/* How far a town is on its way to the GPU: the stages in which it goes
 * there, a piece a frame when it is known to come (Lufia2Hd2dGlAhead). */
enum {
    TOWN_NONE = 0,
    TOWN_VERTICES,               /* its buffer made, filled up to town_sent */
    TOWN_ATLAS,                  /* its pictures, the same */
    TOWN_RESTORE,                /* tiles drawn anew go back as built */
    TOWN_ABOVE,                  /* the view from above */
    TOWN_LIGHT,                  /* the sun's map, or room for a key light's */
    TOWN_WHOLE,
};

/* What a town, a 3D scene, has on the GPU, and what goes with it. The town
 * drawn has these as s_gl's own fields; the last ones drawn, and the next,
 * lie in town_kept, so that going out of a house again costs nothing. */
#define TOWN_FIELDS \
    GLuint town_vao, town_vbo, town_atlas, town_shadow, town_height; \
    /* In a room: the light from the front left (kRoomKey), its depth map \
     * over the room shown, and whether the sun's fields below hold it. */ \
    GLuint town_key; \
    uint32_t town_content;       /* the scene (Lufia2Hd2dTown.content) */ \
    uint32_t town_used; \
    int town_stage; \
    size_t town_sent;            /* bytes, of the stage it is in */ \
    unsigned town_vertices, town_surface_from; \
    bool town_has_walk;          /* furniture walked over, drawn on its own */ \
    /* The scene's shadow-only triangles (the cut-away front walls) lie in \
     * the buffer after the land beyond; only the key light's map draws \
     * them. */ \
    unsigned town_cast_first, town_cast_count; \
    /* Per channel whose water rises: its full state, two quads (what it \
     * shows) after those; bit i: box i is full. */ \
    unsigned town_flood_first; \
    uint64_t town_flooded; \
    bool town_water_moves;      /* all channels, at town_water_y */ \
    float town_water_y; \
    /* Per tile of the town, the words of what its pictures show (as built, \
     * or drawn anew by PatchTown), the frame a patch last asked for it, and \
     * whether it has been drawn anew at all; behind that, per tile, how many \
     * of its rows from the top down cover a sprite whole (TownEdge). */ \
    uint32_t *town_shown, *town_asked; \
    uint8_t *town_touched; \
    uint32_t town_patch_frame; \
    float town_sun[3]; \
    float town_sun_mvp[16]; \
    float town_shadow_px[2];     /* a map pixel in the sun's map; bias */ \
    float town_top_box[3], town_top_y[2]; \
    /* The sun's direction across, for what turns to face it, and whether \
     * its depth map holds: only out of doors. */ \
    float town_right[3]; \
    bool town_sunny, town_key_sun; \
    /* Where tiles were drawn anew since the depth maps were made: the box \
     * (lo, hi) of what shows them. Only that part of the maps is drawn \
     * again, if the rest holds. */ \
    bool town_maps_hold; \
    float town_stale[6]; \
    bool town_fresh;             /* no frame of it drawn since it came up */

typedef struct TownObjects {
    TOWN_FIELDS
} TownObjects;

enum {
    TOWN_KEPT = 2,
    /* Bytes to the GPU a frame while a town comes. */
    TOWN_SLICE = 6 * 1024 * 1024,
};

static struct {
    bool ready, failed;
    char error[512];

    GLuint empty_vao;
    GLuint quad_vao, quad_vbo;
    GLuint texture[3];           /* background, actors, interface */
    unsigned texture_width[3], texture_height[3];

    Program background, reflection, actor, focus, down, up, final,
        blit;
    /* Field. */
    Program field, field_actor;
    GLuint field_lower, field_upper, field_relief;
    unsigned field_wide, field_high;
    /* A staged field. */
    Program stage_ground, stage_card, stage_actor;
    GLuint field_soil;
    unsigned soil_wide, soil_high;
    GLuint depth;                /* of both scene targets, for a staged
                                    field: what stands, then what of it
                                    hides a sprite */
    float *cards;                /* vertices, grown as needed */
    size_t card_room;
    /* World map. */
    Program plane_bake, ground, world_actor;
    GLuint plane_tiles, plane_chars, plane_palette, plane_terrain;
    Target plane;                /* the plane in colour, with mipmaps */
    unsigned plane_wide, plane_high;
    uint64_t plane_signature, blocks_signature;
    bool plane_relief;           /* the plane knows what stands on it */
    unsigned plane_stack;        /* rows its tallest figure is carried up */

    /* A town in real 3D (lufia2_hd2d_town.h). */
    GLuint veil_texture;         /* the sea a cave lies under, and where */
    float veil_box[4], veil_mix[3];   /* its share; how high it lies; 1: a
                                       * surface, all above it dry */
    Program town_far;            /* the land far off, behind a mountain */
    GLuint far_texture;
    float town_ao;
    Program town, town_depth, town_actor, town_cast, town_contact;
    bool town_failed;
    union {                      /* the town drawn, whole or by field */
        struct { TOWN_FIELDS };
        TownObjects town_now;
    };
    TownObjects town_kept[TOWN_KEPT];
    uint32_t town_clock;
    uint32_t town_generation;    /* of the scene drawn, as it came up */
    /* Depth maps not in use, large and small (TakeDepth). */
    GLuint town_spare[2][2];
    /* The sprites' shadows, from the sun, every frame. */
    GLuint town_cast_map, town_cast_fbo;
    float town_cast_mvp[16];
    float town_cast_px[2];       /* a map pixel in it; bias */
    /* A shadow sampler's stand-in while there is no sun map. */
    GLuint town_no_shadow;
    /* On a map of rooms: the cells hidden, as last uploaded, which the
     * height map and the lights were made for. */
    GLuint town_hide;
    bool town_masked;
    unsigned town_hide_wide, town_hide_high;
    uint64_t town_hide_key;
    uint32_t town_hide_generation;
    Lufia2Hd2dTownLight town_lights[24];
    /* A cave's lava: how much of it lies near, and how high. */
    GLuint lava_texture;
    float lava_box[4];           /* x0, z0, 1/width, 1/depth; 0: none */
    float lava_height;
    bool cave;
    unsigned town_light_count;
    float room_doors[4][4];      /* the shown room's doors, as DOR1 */
    float room_door_floor[4];    /* and how high the floor there lies */
    int room_door_count;

    Target scene_back;           /* backdrop + floor, alpha = blur radius */
    Target scene;                /* focused backdrop with the actors on it */
    Target bloom[BLOOM_LEVELS];
    Target output;
    int width, height;
} s_gl;

static void DropTown(void);
static void DropTownExtras(void);
static bool EnsureTownPrograms(void);

static void SetError(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(s_gl.error, sizeof s_gl.error, format, args);
    va_end(args);
    fprintf(stderr, "[hd2d] %s\n", s_gl.error);
}

const char *Lufia2Hd2dGlError(void) { return s_gl.error; }

/* ---- shaders -------------------------------------------------------- */

#define GLSL_VERSION "#version 330 core\n"

/* Shared by every pass that looks into the room. */
#define GLSL_ROOM \
    "uniform vec4 u_pic;\n"      /* width, height, 1/width, 1/height */ \
    "uniform vec4 u_proj;\n"     /* focal, centre x, horizon row, eye */ \
    "uniform vec4 u_cam;\n"      /* camera x, y, z; wall z */ \
    "uniform vec4 u_pp;\n"       /* lens shift x, y; wall base row; time */ \
    "uniform float u_zoom;\n"    /* camera focal length / reference one */ \
    "uniform vec4 u_cast;\n"     /* actor picture: column, row of its first
                                    pixel; 1/width, 1/height */ \
    "vec3 to_linear(vec3 c) { return c * c; }\n" \
    "vec3 to_gamma(vec3 c) { return sqrt(max(c, vec3(0.0))); }\n" \
    "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n" \
    /* Nearest within a texel, a one-pixel linear seam between texels. */ \
    "vec4 sharp(sampler2D t, vec2 p, vec2 footprint) {\n" \
    "  vec2 base = floor(p - 0.5) + 0.5;\n" \
    "  vec2 f = p - base;\n" \
    "  f = clamp((f - 0.5) / max(footprint, vec2(1e-4)) + 0.5, 0.0, 1.0);\n" \
    "  return texture(t, (base + f) * u_pic.zw);\n" \
    "}\n" \
    /* The same, of the actor picture; and a plain tap of it. */ \
    "vec4 sharp_cast(sampler2D t, vec2 p, vec2 footprint) {\n" \
    "  p -= u_cast.xy;\n" \
    "  vec2 base = floor(p - 0.5) + 0.5;\n" \
    "  vec2 f = p - base;\n" \
    "  f = clamp((f - 0.5) / max(footprint, vec2(1e-4)) + 0.5, 0.0, 1.0);\n" \
    "  return texture(t, (base + f) * u_cast.zw);\n" \
    "}\n" \
    "vec4 cast_at(sampler2D t, vec2 p) {\n" \
    "  return texture(t, (p - u_cast.xy) * u_cast.zw);\n" \
    "}\n"

/* The actor shader serves the room, the world map and the field alike, so
 * it is put together when linked: version, this, then for a map its own
 * chunk, then the shader. */
static const char kVersion[] = GLSL_VERSION;
static const char kRoomChunk[] = GLSL_ROOM;

static const char kFullscreenVertex[] =
    GLSL_VERSION
    "void main(void) {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char kQuadVertex[] =
    GLSL_VERSION
    "layout(location = 0) in vec3 a_position;\n"
    "layout(location = 1) in vec4 a_a;\n"
    "layout(location = 2) in vec4 a_b;\n"
    "uniform vec4 u_proj;\n"
    "uniform vec4 u_cam;\n"
    "uniform vec4 u_pp;\n"
    "uniform float u_zoom;\n"
    "uniform vec4 u_ndc;\n"      /* picture -> clip: ax, bx, ay, by */
    "out vec4 v_a;\n"
    "out vec4 v_b;\n"
    "out vec3 v_world;\n"
    "void main(void) {\n"
    "  vec3 v = a_position - u_cam.xyz;\n"
    "  float w = max(v.z, 1.0);\n"
    "  float sx = u_proj.y + u_pp.x + u_proj.x * u_zoom * v.x / w;\n"
    "  float sy = u_proj.z + u_pp.y - u_proj.x * u_zoom * v.y / w;\n"
    "  vec2 ndc = vec2(u_ndc.x * sx + u_ndc.y, u_ndc.z * sy + u_ndc.w);\n"
    "  gl_Position = vec4(ndc * w, 0.0, w);\n"
    "  v_a = a_a;\n"
    "  v_b = a_b;\n"
    "  v_world = a_position;\n"
    "}\n";

/* Backdrop and floor, by casting each pixel's ray into the room. */
static const char kBackgroundFragment[] =
    GLSL_VERSION GLSL_ROOM
    "uniform sampler2D u_background;\n"
    "uniform vec4 u_view;\n"     /* content x, y, 1/width, 1/height */
    "uniform vec4 u_columns;\n"  /* opaque columns x0, x1; brightness^2;
                                     room continuation 0..1 */
    "uniform vec4 u_focus;\n"    /* row, half range, far px/row, near px/row */
    "uniform vec4 u_light;\n"    /* pool x, z, radius; maximum blur */
    "uniform vec4 u_look;\n"     /* relief, fog amount, ambient, key */
    "uniform vec3 u_fog;\n"
    "out vec4 o_colour;\n"
    /* The picture, continued past each edge by its mirror image, so a
     * camera that leaves the reference still sees a room. */
    "vec2 room_texel(vec2 p) {\n"
    "  float w = u_columns.y - u_columns.x;\n"
    "  float t = (p.x - u_columns.x) / w;\n"
    "  t = 1.0 - abs(mod(t, 2.0) - 1.0);\n"
    "  float v = 1.0 - abs(mod(p.y / u_pic.y, 2.0) - 1.0);\n"
    "  return vec2(u_columns.x + clamp(t * w, 0.5, w - 0.5),\n"
    "              clamp(v * u_pic.y, 0.5, u_pic.y - 0.5));\n"
    "}\n"
    "void main(void) {\n"
    "  vec2 unit = (gl_FragCoord.xy - u_view.xy) * u_view.zw;\n"
    "  vec2 s = vec2(unit.x * u_pic.x, (1.0 - unit.y) * u_pic.y);\n"
    "  float focal = u_proj.x, eye = u_proj.w;\n"
    "  vec3 cam = u_cam.xyz;\n"
    "  vec3 ray = vec3((s.x - u_proj.y - u_pp.x) / (focal * u_zoom),\n"
    "                  -(s.y - u_proj.z - u_pp.y) / (focal * u_zoom), 1.0);\n"
    "  float t_wall = u_cam.w - cam.z;\n"
    "  vec3 hit = cam + t_wall * ray;\n"
    "  bool on_floor = false;\n"
    "  if (ray.y < -1e-5) {\n"
    "    float t_floor = (-eye - cam.y) / ray.y;\n"
    "    if (t_floor > 0.0 && t_floor < t_wall) {\n"
    "      hit = cam + t_floor * ray;\n"
    "      on_floor = true;\n"
    "    }\n"
    "  }\n"
    /* Where the reference camera saw this point of the room. */
    "  vec2 r = vec2(u_proj.y + focal * hit.x / hit.z,\n"
    "                u_proj.z - focal * hit.y / hit.z);\n"
    "  vec2 footprint = fwidth(r);\n"
    "  vec3 colour = to_linear(sharp(u_background, room_texel(r),\n"
    "                                footprint).rgb);\n"
    /* A picture with holes in it is mid-transition: do not repeat them. */
    "  if (r.x < u_columns.x || r.x > u_columns.y) colour *= u_columns.w;\n"
    /* Relief: the painting's own shading read as height, lit from upper
     * left. Smooth taps, so it models forms rather than pixel edges. */
    "  vec2 slope = vec2(-0.9, -1.1);\n"
    "  float lit_side = luma(texture(u_background,\n"
    "      room_texel(r + slope) * u_pic.zw).rgb);\n"
    "  float dark_side = luma(texture(u_background,\n"
    "      room_texel(r - slope) * u_pic.zw).rgb);\n"
    "  colour *= 1.0 + u_look.x * clamp((lit_side - dark_side) * 2.2,\n"
    "                                   -0.6, 0.9);\n"
    /* A pool of light where the fight is; the room falls away around it. */
    "  vec3 from_pool = (hit - vec3(u_light.x, -eye, u_light.y)) *\n"
    "                   vec3(1.0, 0.55, 1.0) / u_light.z;\n"
    "  float pool = 1.0 / (1.0 + 1.5 * dot(from_pool, from_pool));\n"
    "  colour *= u_look.z + u_look.w * pool;\n"
    /* Where backdrop and floor meet, each shades the other. */
    "  float corner = on_floor ? (u_cam.w - hit.z) : (hit.y + eye);\n"
    "  colour *= 1.0 - 0.30 * exp(-max(corner, 0.0) / (0.045 * u_cam.w));\n"
    "  float far = clamp(hit.z / u_cam.w, 0.0, 1.0);\n"
    "  colour = mix(colour,\n"
    "               u_fog * (0.6 * u_columns.z + 1.6 * luma(colour)),\n"
    "               u_look.y * far * far);\n"
    /* Blur radius. On the floor a thin lens makes it linear in the picture
     * row a depth appears on, and the backdrop is one depth throughout. */
    "  float row = u_proj.z + focal * eye / hit.z;\n"
    "  float away = row - u_focus.x;\n"
    "  float blur = max(abs(away) - u_focus.y, 0.0) *\n"
    "               (away < 0.0 ? u_focus.z : u_focus.w);\n"
    "  o_colour = vec4(colour, min(blur, u_light.w));\n"
    "}\n";

/* The floor's faint mirror image of an actor. */
static const char kReflectionFragment[] =
    GLSL_VERSION GLSL_ROOM
    "uniform sampler2D u_actors;\n"
    "in vec4 v_a;\n"             /* picture x, mirrored row, depth, gloss */
    "in vec4 v_b;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  float depth = v_a.z;\n"
    "  vec2 p = v_a.xy;\n"
    "  p.x += sin(p.y * 1.9 + u_pp.w * 1.4) * 0.55 * depth;\n"
    "  vec4 sum = vec4(0.0);\n"
    "  float spread = 0.6 + 1.8 * depth;\n"
    "  for (int i = -2; i <= 2; i++) {\n"
    "    vec2 q = p + vec2(float(i) * spread * 0.5, 0.0);\n"
    "    if (q.x >= v_b.x && q.x <= v_b.z && q.y >= v_b.y && q.y <= v_b.w)\n"
    "      sum += cast_at(u_actors, q);\n"
    "  }\n"
    "  sum /= 5.0;\n"
    "  float fade = v_a.w * pow(1.0 - depth, 1.6);\n"
    "  o_colour = vec4(to_linear(sum.rgb) * fade, sum.a * fade * 0.55);\n"
    "}\n";

/* An actor billboard. */
static const char kActorFragment[] =
    "uniform sampler2D u_actors;\n"
    "in vec4 v_a;\n"             /* picture x, row, unlit flag, pool light */
    "in vec4 v_b;\n"             /* actor x0, y0, x1, foot */
    "in vec3 v_world;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 p = v_a.xy;\n"
    "  vec2 footprint = fwidth(p);\n"
    "  if (p.x < v_b.x || p.x > v_b.z || p.y < v_b.y || p.y > v_b.w)\n"
    "    discard;\n"
    "#ifdef FIELD\n"
    /* The game's own rule: a sprite is hidden where the map draws a tile
     * over it, and nowhere else. */
    "  if (in_window(p - u_window.xy) &&\n"
    "      texelFetch(u_relief, ivec2(p - u_window.xy), 0).b > 0.5)\n"
    "    discard;\n"
    "#elif defined(WORLD)\n"
    /* A mountain between the eye and where this stands is in front of it. */
    "  Ray ray = view_ray(picture_point());\n"
    "  float mine = (u_eye.y + u_eye.z * u_tilt.y - v_world.z) /\n"
    "               max(-ray.along.y, 1e-4);\n"
    "  if (ray.reach - terrain(ray).back < mine - 0.05) discard;\n"
    "#endif\n"
    "  vec4 texel = sharp_cast(u_actors, p, footprint);\n"
    "  if (texel.a < 0.004) discard;\n"
    "  vec3 colour = to_linear(texel.rgb / texel.a);\n"
    "  if (v_a.z < 0.5) {\n"
    "    colour *= mix(1.0, v_a.w, 0.40);\n"
    /* Light catches the edge that faces it. */
    "    float behind = cast_at(u_actors, p + vec2(-1.0, -1.0)).a;\n"
    "    colour += vec3(1.0, 0.86, 0.62) * 0.20 * (1.0 - behind) *\n"
    "              (0.35 + luma(colour));\n"
    "  }\n"
    "  o_colour = vec4(colour * texel.a, texel.a);\n"
    "}\n";

/* Depth of field for the room: a disc as wide as the stored blur radius. */
static const char kFocusFragment[] =
    GLSL_VERSION
    "uniform sampler2D u_source;\n"
    "uniform vec2 u_texel;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 uv = gl_FragCoord.xy * u_texel;\n"
    "  vec4 centre = textureLod(u_source, uv, 0.0);\n"
    "  float radius = centre.a;\n"
    "  if (radius < 0.5) {\n"
    "    o_colour = vec4(centre.rgb, 1.0);\n"
    "    return;\n"
    "  }\n"
    "  float lod = max(log2(radius) - 1.5, 0.0);\n"
    "  vec3 sum = centre.rgb;\n"
    "  float weight = 1.0;\n"
    "  for (int i = 0; i < 18; i++) {\n"
    "    float fi = float(i);\n"
    "    float reach = sqrt((fi + 0.5) / 18.0) * radius;\n"
    "    float turn = fi * 2.39996323;\n"
    "    vec4 tap = textureLod(u_source,\n"
    "        uv + vec2(cos(turn), sin(turn)) * reach * u_texel, lod);\n"
    /* A sharp neighbour does not smear into a soft pixel. */
    "    float w = clamp(tap.a - reach + 1.5, 0.15, 1.0);\n"
    "    sum += tap.rgb * w;\n"
    "    weight += w;\n"
    "  }\n"
    "  o_colour = vec4(sum / weight, 1.0);\n"
    "}\n";

static const char kDownFragment[] =
    GLSL_VERSION
    "uniform sampler2D u_source;\n"
    "uniform vec2 u_texel;\n"    /* of the source */
    "uniform float u_threshold;\n"
    "out vec4 o_colour;\n"
    "vec3 bright(vec3 c) {\n"
    "  if (u_threshold <= 0.0) return c;\n"
    "  float l = max(c.r, max(c.g, c.b));\n"
    "  float knee = u_threshold * 0.6;\n"
    "  float soft = clamp(l - u_threshold + knee, 0.0, 2.0 * knee);\n"
    "  soft = soft * soft / (4.0 * knee + 1e-4);\n"
    "  return c * max(soft, l - u_threshold) / max(l, 1e-4);\n"
    "}\n"
    "void main(void) {\n"
    "  vec2 uv = gl_FragCoord.xy * 2.0 * u_texel;\n"
    "  vec2 h = u_texel;\n"
    "  vec3 sum = bright(texture(u_source, uv).rgb) * 4.0;\n"
    "  sum += bright(texture(u_source, uv + vec2(-h.x, -h.y)).rgb);\n"
    "  sum += bright(texture(u_source, uv + vec2(h.x, -h.y)).rgb);\n"
    "  sum += bright(texture(u_source, uv + vec2(-h.x, h.y)).rgb);\n"
    "  sum += bright(texture(u_source, uv + vec2(h.x, h.y)).rgb);\n"
    "  o_colour = vec4(sum / 8.0, 1.0);\n"
    "}\n";

static const char kUpFragment[] =
    GLSL_VERSION
    "uniform sampler2D u_source;\n"
    "uniform vec2 u_texel;\n"    /* of the source */
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 uv = gl_FragCoord.xy * 0.5 * u_texel;\n"
    "  vec2 h = u_texel * 0.5;\n"
    "  vec3 sum = texture(u_source, uv + vec2(-h.x * 2.0, 0.0)).rgb;\n"
    "  sum += texture(u_source, uv + vec2(-h.x, h.y)).rgb * 2.0;\n"
    "  sum += texture(u_source, uv + vec2(0.0, h.y * 2.0)).rgb;\n"
    "  sum += texture(u_source, uv + vec2(h.x, h.y)).rgb * 2.0;\n"
    "  sum += texture(u_source, uv + vec2(h.x * 2.0, 0.0)).rgb;\n"
    "  sum += texture(u_source, uv + vec2(h.x, -h.y)).rgb * 2.0;\n"
    "  sum += texture(u_source, uv + vec2(0.0, -h.y * 2.0)).rgb;\n"
    "  sum += texture(u_source, uv + vec2(-h.x, -h.y)).rgb * 2.0;\n"
    "  o_colour = vec4(sum / 12.0, 1.0);\n"
    "}\n";

/* Glow, air, grade, and the interface laid over the finished picture. */
static const char kFinalFragment[] =
    GLSL_VERSION GLSL_ROOM
    "uniform sampler2D u_scene;\n"
    "uniform sampler2D u_bloom;\n"
    "uniform sampler2D u_interface;\n"
    "uniform vec2 u_face;\n"    /* how far the interface is moved */
    "uniform vec4 u_view;\n"
    "uniform vec2 u_texel;\n"
    "uniform vec4 u_air;\n"      /* ray amount, dust amount, brightness;
                                    1 when dust shows only where it is lit */
    "uniform vec3 u_ray;\n"
    "uniform vec3 u_mote;\n"
    "uniform float u_wave[224];\n" /* per line, pixels to the right */
    "uniform int u_waved;\n"
    "uniform float u_face_lit;\n"  /* a held interface fades too */
    "out vec4 o_colour;\n"
    "float hash(vec2 p) {\n"
    "  vec3 q = fract(vec3(p.xyx) * 0.1031);\n"
    "  q += dot(q, q.yzx + 33.33);\n"
    "  return fract((q.x + q.y) * q.z);\n"
    "}\n"
    "vec2 hash2(vec2 p) {\n"
    "  return vec2(hash(p), hash(p + 71.7));\n"
    "}\n"
    /* Shafts from a source above and to the left of the frame. */
    "float shafts(vec2 s, float time) {\n"
    "  vec2 from = s - vec2(u_proj.y - 0.80 * u_pic.x, -0.85 * u_pic.y);\n"
    "  float angle = atan(from.y, from.x);\n"
    "  float bands = 0.5 + 0.24 * sin(angle * 37.0 + time * 0.11) +\n"
    "                0.17 * sin(angle * 97.0 - time * 0.17 + 1.7) +\n"
    "                0.09 * sin(angle * 211.0 + time * 0.23 + 4.1);\n"
    "  bands = smoothstep(0.56, 1.0, bands);\n"
    "  float reach = smoothstep(2.7, 0.9, length(from) / u_pic.x);\n"
    "  float lift = smoothstep(u_pic.y * 0.82, u_pic.y * 0.12, s.y);\n"
    "  return bands * reach * lift;\n"
    "}\n"
    /* Motes at three distances: the nearest are large and out of focus. */
    "float motes(vec2 s, float time) {\n"
    "  float sum = 0.0;\n"
    "  for (int layer = 0; layer < 3; layer++) {\n"
    "    float fl = float(layer);\n"
    "    float cell = 30.0 + 26.0 * fl;\n"
    "    float size = 0.50 + 0.75 * fl;\n"
    "    vec2 drift = vec2(2.2 + 1.9 * fl, -1.1 - 0.9 * fl);\n"
    "    vec2 q = s + time * drift + fl * 19.3;\n"
    "    vec2 home = floor(q / cell - 0.5);\n"
    "    for (int j = 0; j <= 1; j++) {\n"
    "      for (int i = 0; i <= 1; i++) {\n"
    "        vec2 id = home + vec2(float(i), float(j));\n"
    "        vec2 h = hash2(id + fl * 37.1);\n"
    "        if (h.x + h.y < 0.95) continue;\n"
    "        vec2 at = (id + 0.15 + 0.7 * h) * cell +\n"
    "                  2.8 * vec2(sin(time * 0.61 + h.x * 6.283),\n"
    "                             cos(time * 0.47 + h.y * 6.283));\n"
    "        vec2 d = (q - at) / size;\n"
    "        float glint = 0.55 + 0.45 * sin(time * (0.9 + 1.7 * h.x) +\n"
    "                                        h.y * 6.283);\n"
    "        sum += glint * exp(-dot(d, d)) / (1.0 + 0.9 * fl);\n"
    "      }\n"
    "    }\n"
    "  }\n"
    "  return sum;\n"
    "}\n"
    "void main(void) {\n"
    "  vec2 uv = gl_FragCoord.xy * u_texel;\n"
    "  vec2 unit = (gl_FragCoord.xy - u_view.xy) * u_view.zw;\n"
    "  vec2 s = vec2(unit.x * u_pic.x, (1.0 - unit.y) * u_pic.y);\n"
    "  vec2 footprint = fwidth(s);\n"
    "  if (u_waved != 0) {\n"
    "    float row = clamp(s.y - 0.5, 0.0, 222.99);\n"
    "    float over = mix(u_wave[int(row)], u_wave[int(row) + 1],\n"
    "                     fract(row));\n"
    "    s.x += over;\n"
    "    uv.x += over / (u_pic.x * u_view.z) * u_texel.x;\n"
    "    if (uv.x < 0.0 || uv.x > 1.0) {\n"
    "      o_colour = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "      return;\n"
    "    }\n"
    "  }\n"
    "  vec3 colour = textureLod(u_scene, uv, 0.0).rgb;\n"
    "  colour += texture(u_bloom, uv).rgb * 0.36;\n"
    "  float lit = u_air.z * u_air.z;\n"
    "  colour += u_ray * (u_air.x * lit * shafts(s, u_pp.w));\n"
    /* In a room the void beyond the walls has no light for dust to drift
     * through. */
    "  float shown = mix(1.0, smoothstep(0.004, 0.06,\n"
    "      luma(textureLod(u_scene, uv, 4.0).rgb)), u_air.w);\n"
    "  colour += u_mote * (u_air.y * lit * shown * 0.34 * motes(s, u_pp.w));\n"
    /* A shoulder for what the glow pushes past white. */
    "  colour = colour / (1.0 + max(colour - 0.75, 0.0) * 0.55);\n"
    "  vec2 off = uv - 0.5;\n"
    "  off.x *= 0.92;\n"
    "  colour *= 1.0 - 0.62 * smoothstep(0.30, 0.86, length(off));\n"
    "  vec3 graded = to_gamma(colour);\n"
    "  float tone = luma(graded);\n"
    "  graded = mix(vec3(tone), graded, 1.12);\n"
    "  graded += vec3(-0.012, -0.004, 0.022) * (1.0 - tone) +\n"
    "            vec3(0.020, 0.008, -0.016) * tone;\n"
    "  graded = clamp(graded, 0.0, 1.0);\n"
    /* The interface is flat and exact: it is the SNES picture's own. */
    "  vec2 at = s - u_face;\n"
    "  if (clamp(at, vec2(0.0), u_pic.xy) == at) {\n"
    "    vec4 face = sharp(u_interface, at, footprint);\n"
    "    face.rgb *= u_face_lit;\n"
    /* A translucent panel reads as glass: what lies under it is out of
     * focus. */
    "    float glass = smoothstep(0.25, 0.45, face.a) *\n"
    "                  (1.0 - smoothstep(0.60, 0.90, face.a));\n"
    "    if (glass > 0.0) {\n"
    "      vec3 soft = vec3(0.0);\n"
    "      for (int i = 0; i < 6; i++) {\n"
    "        float turn = float(i) * 1.0472;\n"
    "        soft += textureLod(u_scene, uv + vec2(cos(turn), sin(turn)) *\n"
    "                           u_texel * 10.0, 3.0).rgb;\n"
    "      }\n"
    "      soft = to_gamma(soft / 6.0);\n"
    "      graded = mix(graded, soft, 0.85 * glass);\n"
    "    }\n"
    "    graded = face.rgb + (1.0 - face.a) * graded;\n"
    "  }\n"
    "  float grain = hash(gl_FragCoord.xy + fract(u_pp.w) * 61.0);\n"
    "  graded += (grain - 0.5) / 160.0;\n"
    "  o_colour = vec4(graded, 1.0);\n"
    "}\n";

/* World map: the plane's characters and palette resolved to colour once,
 * so the ground pass can filter it like any picture. Alpha is zero on a
 * texel that lies flat; on one that stands it is one more than four times
 * how far, in texels, its card's foot lies south of its own block. */
static const char kPlaneBakeFragment[] =
    GLSL_VERSION
    "uniform sampler2D u_tiles;\n"
    "uniform sampler2D u_chars;\n"
    "uniform sampler2D u_palette;\n"   /* alpha: not a colour of the ground */
    "uniform sampler2D u_terrain;\n"   /* per block: r stands, b rows below */
    "out vec4 o_colour;\n"
    "int byte_at(sampler2D t, ivec2 p) {\n"
    "  return int(texelFetch(t, p, 0).r * 255.0 + 0.5);\n"
    "}\n"
    "void main(void) {\n"
    "  ivec2 pixel = ivec2(gl_FragCoord.xy);\n"
    "  ivec2 inside = pixel & 7;\n"
    "  int at = byte_at(u_tiles, pixel >> 3) * 64 + inside.y * 8 +\n"
    "           inside.x;\n"
    "  int index = byte_at(u_chars, ivec2(at & 127, at >> 7));\n"
    "  vec4 entry = texelFetch(u_palette, ivec2(index, 0), 0);\n"
    "  ivec2 blocks = textureSize(u_terrain, 0);\n"
    "  ivec2 block = (pixel >> 4) & (blocks - 1);\n"
    "  vec3 here = texelFetch(u_terrain, block, 0).rgb;\n"
    "  float rows = here.b * 255.0 / 64.0;\n"
    /* A great peak is drawn over the lesser ones beside it, which share its
     * blocks: they are carried part of the way up, not cut off. */
    "  if (here.r > 0.75) {\n"
    "    float t = (float(pixel.x & 15) + 0.5) / 16.0 - 0.5;\n"
    "    ivec2 beside = ivec2((block.x + (t < 0.0 ? -1 : 1)) &\n"
    "                         (blocks.x - 1), block.y);\n"
    "    vec3 there = texelFetch(u_terrain, beside, 0).rgb;\n"
    "    rows = mix(rows, there.r > 0.75 ? there.b * 255.0 / 64.0 : 0.0,\n"
    "               abs(t));\n"
    "  }\n"
    /* On the mossy mountain the greens stand too, and the trees behind it,
     * of half alpha, do not: see MOSS_BLOCK. */
    "  bool mossy = abs(here.r * 255.0 - 160.0) < 1.0;\n"
    "  bool figure = mossy ? entry.a < 0.25 || entry.a > 0.75\n"
    "                      : entry.a > 0.25;\n"
    "  float stands = figure ? step(0.25, here.r) : 0.0;\n"
    "  o_colour = vec4(entry.rgb,\n"
    "                  stands * (1.0 + floor(rows * 64.0 + 0.5)) / 255.0);\n"
    "}\n";

/* Shared by the world map's passes: the tilted camera, and the ray it sends
 * through a point of the picture. */
#define GLSL_WORLD \
    "uniform vec4 u_eye;\n"      /* focus x, y on plane; distance; focal */ \
    "uniform vec4 u_tilt;\n"     /* pitch sin, cos; centre column; focus row */ \
    "uniform float u_stretch;\n" /* of the picture, down the screen */ \
    "struct Ray {\n" \
    "  vec2 ground;\n"           /* where it meets the plane */ \
    "  vec2 along;\n"            /* travel over the plane per unit of reach */ \
    "  float fall;\n"            /* descent per unit of reach */ \
    "  float reach;\n"           /* how far it goes to meet the plane */ \
    "};\n" \
    "Ray view_ray(vec2 s) {\n" \
    "  float across = (s.x - u_tilt.z) / u_eye.w;\n" \
    "  float above = (u_tilt.w - s.y) / (u_eye.w * u_stretch);\n" \
    "  Ray ray;\n" \
    /* How steeply the ray descends; none of the sky's rays do. */ \
    "  ray.fall = u_tilt.x - above * u_tilt.y;\n" \
    "  ray.reach = u_eye.z * u_tilt.x / max(ray.fall, 1e-4);\n" \
    "  ray.along = vec2(across, -(above * u_tilt.x + u_tilt.y));\n" \
    "  ray.ground = vec2(u_eye.x, u_eye.y + u_eye.z * u_tilt.y) +\n" \
    "               ray.along * ray.reach;\n" \
    "  return ray;\n" \
    "}\n"

/* What stands on the world map. The game draws this map as it draws
 * everything on it, seen from the south, and a block holds one row of
 * figures: peaks, trees, a village. So each row of blocks stands as a card
 * that leans back from its southern edge with its own picture on its face.
 * Lying down it was squashed by the camera's tilt; leaning, it shows as it
 * was drawn, and whatever is behind is hidden below its crest. Only the
 * figure leans. The ground drawn around it stays where it is, which cuts the
 * card to the figure's outline.
 *
 * A ray is walked texel by texel from where it comes under the tallest
 * crest to where it meets the plane. */
#define GLSL_TERRAIN \
    "uniform sampler2D u_plane;\n"    /* alpha: see the bake */ \
    "uniform sampler2D u_terrain;\n"  /* per block: see UploadBlocks */ \
    "uniform vec4 u_extent;\n"   /* plane width, height, 1/width, 1/height */ \
    "uniform vec4 u_rise;\n"     /* height per texel of depth; tallest crest;
                                    1 when the terrain is known */ \
    "uniform vec4 u_view;\n"     /* content x, y, 1/width, 1/height */ \
    "struct Hit {\n" \
    "  vec2 at;\n" \
    "  float height;\n" \
    "  float back;\n"            /* reach it falls short of the plane by */ \
    "  ivec2 cell;\n" \
    "  bool wall;\n"             /* met a texel's side, not its face */ \
    "};\n" \
    "vec2 picture_point() {\n" \
    "  vec2 unit = (gl_FragCoord.xy - u_view.xy) * u_view.zw;\n" \
    "  return vec2(unit.x * u_pic.x, (1.0 - unit.y) * u_pic.y);\n" \
    "}\n" \
    "float card(ivec2 cell) {\n" \
    "  return texelFetch(u_plane, cell & (ivec2(u_extent.xy) - 1), 0).a;\n" \
    "}\n" \
    /* Where the card of a standing texel has its foot. */ \
    "float foot(ivec2 cell, float a) {\n" \
    "  return (floor(float(cell.y) / 16.0) + 1.0) * 16.0 +\n" \
    "         (a * 255.0 - 1.0) * 0.25;\n" \
    "}\n" \
    "float height_at(vec2 p) {\n" \
    "  ivec2 cell = ivec2(floor(p));\n" \
    "  float a = card(cell);\n" \
    "  return a > 0.0 ? u_rise.x * (foot(cell, a) - p.y) : 0.0;\n" \
    "}\n" \
    "vec4 block_at(ivec2 block) {\n" \
    "  return texelFetch(u_terrain,\n" \
    "                    block & (textureSize(u_terrain, 0) - 1), 0);\n" \
    "}\n" \
    "float figures_near(vec2 p) {\n" \
    "  return block_at(ivec2(floor(p / 16.0))).g;\n" \
    "}\n" \
    "Hit terrain(Ray ray) {\n" \
    "  Hit hit;\n" \
    "  hit.at = ray.ground;\n" \
    "  hit.height = 0.0;\n" \
    "  hit.back = 0.0;\n" \
    "  hit.cell = ivec2(floor(ray.ground));\n" \
    "  hit.wall = false;\n" \
    "  if (u_rise.z < 0.5 || ray.fall <= 1e-4) return hit;\n" \
    /* An opening in the ground is seen past whatever stands before it. */ \
    "  float lies = block_at(ivec2(floor(ray.ground / 16.0))).r;\n" \
    "  if (lies > 0.06 && lies < 0.25) return hit;\n" \
    "  float span = u_rise.y / ray.fall;\n" \
    "  vec2 from = ray.ground - ray.along * span;\n" \
    "  if (figures_near(ray.ground) + figures_near(from) +\n" \
    "      figures_near(0.5 * (ray.ground + from)) == 0.0)\n" \
    "    return hit;\n" \
    "  vec2 along = ray.along;\n" \
    "  if (abs(along.x) < 1e-6) along.x = 1e-6;\n" \
    "  ivec2 cell = ivec2(floor(from));\n" \
    "  ivec2 onward = ivec2(sign(along));\n" \
    "  vec2 pace = 1.0 / abs(along);\n" \
    "  vec2 next = (vec2(cell) + max(sign(along), 0.0) - from) / along;\n" \
    "  float s = 0.0, met = span;\n" \
    "  for (int i = 0; i < 160; i++) {\n" \
    /* A block the ray cannot meet anything in is crossed in one step: one
     * with no figure, or one it leaves still above the crest. */ \
    "    ivec2 block = cell >> 4;\n" \
    "    vec4 info = block_at(block);\n" \
    "    vec2 edge = (vec2(block + max(onward, ivec2(0))) * 16.0 - from) /\n" \
    "                along;\n" \
    "    float across = min(edge.x, edge.y);\n" \
    "    if (info.a < 0.75 ||\n" \
    "        u_rise.y - ray.fall * across >= u_rise.x * 48.0 * info.g) {\n" \
    "      s = across;\n" \
    "      if (s >= span) {\n" \
    "        cell = ivec2(floor(ray.ground));\n" \
    "        break;\n" \
    "      }\n" \
    /* Into the next block by count, not by rounding. */ \
    "      ivec2 low = block * 16;\n" \
    "      cell = clamp(ivec2(floor(from + along * s)), low, low + 15);\n" \
    "      if (edge.x < edge.y)\n" \
    "        cell.x = onward.x > 0 ? low.x + 16 : low.x - 1;\n" \
    "      else\n" \
    "        cell.y = onward.y > 0 ? low.y + 16 : low.y - 1;\n" \
    "      next = (vec2(cell) + max(sign(along), 0.0) - from) / along;\n" \
    "      continue;\n" \
    "    }\n" \
    "    float leave = min(next.x, next.y);\n" \
    "    float a = card(cell);\n" \
    "    if (a > 0.0 || leave >= span) {\n" \
    /* The card's face over this texel, as a line along the ray. */ \
    "      float stands = a > 0.0 ? u_rise.x : 0.0;\n" \
    "      float here = stands * (foot(cell, a) - from.y);\n" \
    "      float climb = -stands * along.y;\n" \
    "      float meet = (u_rise.y - here) / (ray.fall + climb);\n" \
    "      if (meet <= s) {\n" \
    "        met = s;\n" \
    "        hit.wall = true;\n" \
    "        break;\n" \
    "      }\n" \
    "      if (meet <= leave) {\n" \
    "        met = meet;\n" \
    "        break;\n" \
    "      }\n" \
    "    }\n" \
    "    if (next.x < next.y) {\n" \
    "      cell.x += onward.x;\n" \
    "      next.x += pace.x;\n" \
    "    } else {\n" \
    "      cell.y += onward.y;\n" \
    "      next.y += pace.y;\n" \
    "    }\n" \
    "    s = leave;\n" \
    "  }\n" \
    "  met = min(met, span);\n" \
    "  hit.cell = cell;\n" \
    "  hit.back = span - met;\n" \
    "  hit.at = from + along * met;\n" \
    "  hit.height = u_rise.y - ray.fall * met;\n" \
    "  return hit;\n" \
    "}\n"

/* What the room's actor shader needs to stand on the world map
 * instead. */
static const char kWorldVersion[] = GLSL_VERSION "#define WORLD\n";
static const char kWorldChunk[] = GLSL_WORLD GLSL_TERRAIN;

/* World map ground: each pixel's ray, met with the plane or with what
 * stands on it. */
static const char kGroundFragment[] =
    GLSL_VERSION GLSL_ROOM GLSL_WORLD GLSL_TERRAIN
    "uniform vec4 u_focus;\n"    /* far, near blur per distance; maximum;
                                    brightness^2 */
    "uniform vec4 u_haze;\n"     /* colour; amount */
    "out vec4 o_colour;\n"
    "float hash(vec2 p) {\n"
    "  vec3 q = fract(vec3(p.xyx) * 0.1031);\n"
    "  q += dot(q, q.yzx + 33.33);\n"
    "  return fract((q.x + q.y) * q.z);\n"
    "}\n"
    "float noise(vec2 p) {\n"
    "  vec2 i = floor(p), f = fract(p);\n"
    "  f = f * f * (3.0 - 2.0 * f);\n"
    "  return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x),\n"
    "             mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0, 1.0)),\n"
    "                 f.x), f.y);\n"
    "}\n"
    "void main(void) {\n"
    "  Ray ray = view_ray(picture_point());\n"
    "  vec2 footprint = fwidth(ray.ground);\n"
    "  vec2 dx = dFdx(ray.ground) * u_extent.zw;\n"
    "  vec2 dy = dFdy(ray.ground) * u_extent.zw;\n"
    "  vec3 haze = u_haze.rgb * u_focus.w;\n"
    "  if (ray.fall <= 1e-4) {\n"
    "    vec3 zenith = vec3(0.16, 0.34, 0.70) * u_focus.w;\n"
    "    o_colour = vec4(mix(haze, zenith, clamp(-ray.fall * 3.0, 0.0, 1.0)),\n"
    "                    u_focus.z);\n"
    "    return;\n"
    "  }\n"
    "  Hit hit = terrain(ray);\n"
    "  vec2 p = hit.at;\n"
    "  float mine = card(hit.cell);\n"
    "  vec3 colour;\n"
    "  if (hit.wall) {\n"
    "    colour = texelFetch(u_plane,\n"
    "                        hit.cell & (ivec2(u_extent.xy) - 1), 0).rgb;\n"
    "  } else {\n"
    /* Crisp texels up close, filtered ones where they shrink. A leaning
     * face shows its texels taller than the ground does. */
    "    float lean = mine > 0.0 ? u_rise.x * -ray.along.y : 0.0;\n"
    "    vec2 seam = footprint * vec2(1.0, ray.fall / (ray.fall + lean));\n"
    "    vec2 base = floor(p - 0.5) + 0.5;\n"
    "    vec2 f = clamp((p - base - 0.5) / max(seam, vec2(1e-4)) + 0.5,\n"
    "                   0.0, 1.0);\n"
    /* Texels blend along a seam only with their neighbours on the same
     * card: across a crest the texel beside this one is not what shows. */
    "    if (u_rise.z > 0.5) {\n"
    "      ivec2 low = ivec2(floor(p - 0.5));\n"
    "      ivec2 side = clamp(hit.cell - low, ivec2(0), ivec2(1));\n"
    "      ivec2 other = hit.cell + 1 - 2 * side;\n"
    "      if (card(ivec2(other.x, hit.cell.y)) != mine) f.x = float(side.x);\n"
    "      if (card(ivec2(hit.cell.x, other.y)) != mine) f.y = float(side.y);\n"
    "    }\n"
    "    colour = textureGrad(u_plane, (base + f) * u_extent.zw, dx, dy).rgb;\n"
    "  }\n"
    "  colour = to_linear(colour) * u_focus.w;\n"
    "  if (u_rise.z > 0.5 && block_at(ivec2(floor(p / 16.0))).a > 0.25) {\n"
    /* What stands is lit from above: bright at its crest, dim at its
     * foot. */
    "    if (mine > 0.0)\n"
    "      colour *= mix(0.84, 1.10,\n"
    "                    smoothstep(0.0, u_rise.x * 16.0, hit.height));\n"
    /* And throws its shadow east and to the south. */
    "    float shade = 0.0;\n"
    "    for (int k = 1; k <= 8; k++) {\n"
    "      float along = float(k) / 8.0;\n"
    "      float t = along * along * u_rise.y;\n"
    "      float over = height_at(p - vec2(0.72, 0.52) * t) -\n"
    "                   (hit.height + t);\n"
    "      shade = max(shade, smoothstep(0.0, 1.2, over) *\n"
    "                         (1.0 - 0.45 * along));\n"
    "    }\n"
    "    colour *= 1.0 - 0.46 * shade;\n"
    "  }\n"
    /* Relief from the map's own shading, lit from the north-west: read
     * within one card, since what lies beside a crest in the plane is not
     * what lies beside it in the picture. */
    "  vec2 slope = vec2(-0.9, -1.1);\n"
    "  vec4 lit_side = textureGrad(u_plane, (p + slope) * u_extent.zw,\n"
    "                              dx, dy);\n"
    "  vec4 dark_side = textureGrad(u_plane, (p - slope) * u_extent.zw,\n"
    "                               dx, dy);\n"
    "  if (card(ivec2(floor(p + slope))) == mine &&\n"
    "      card(ivec2(floor(p - slope))) == mine)\n"
    "    colour *= 1.0 + 0.30 * clamp((luma(lit_side.rgb) -\n"
    "                                  luma(dark_side.rgb)) * 2.2,\n"
    "                                 -0.6, 0.9);\n"
    /* Cloud shadows drifting over the land. */
    "  vec2 drift = (p + u_pp.w * vec2(7.0, 3.0)) / 230.0;\n"
    "  float cloud = 0.50 * noise(drift) + 0.28 * noise(drift * 2.1 + 5.0) +\n"
    "                0.14 * noise(drift * 4.3 + 9.0) +\n"
    "                0.08 * noise(drift * 8.9 + 2.0);\n"
    "  colour *= 1.0 - 0.20 * smoothstep(0.40, 0.78, cloud);\n"
    "  float far = (ray.reach - hit.back) / u_eye.z;\n"
    "  colour = mix(colour, haze,\n"
    "               u_haze.a * (1.0 - exp(-max(far - 1.0, 0.0) * 0.42)));\n"
    "  float blur = far > 1.0 ? (far - 1.30) * u_focus.x\n"
    "                         : (0.80 - far) * u_focus.y;\n"
    "  o_colour = vec4(colour, clamp(blur, 0.0, u_focus.z));\n"
    "}\n";

/* A town or a dungeon. It is shown as the game shows it, from the game's
 * own point of view and pixel for pixel: nothing moves against anything
 * else. What it gains is light. Every pixel of the map's picture has a
 * height -- it shows a point that many rows above the ground, and as many
 * rows south of where it is drawn -- and from the heights come the shadows
 * things throw, the shade at their feet and the fall of the light. */
#define GLSL_FIELD \
    "uniform sampler2D u_lower;\n" \
    "uniform sampler2D u_upper;\n" \
    "uniform sampler2D u_relief;\n"   /* r upper, g lower height; b: drawn
                                         over the sprites; a: the upper
                                         layer has picture */ \
    "uniform vec4 u_window;\n"   /* picture column, row of the window's first
                                    pixel; its size in pixels */ \
    "uniform vec4 u_rise;\n"     /* -; greatest height in rows; -; 1 when
                                    anything has height */ \
    "uniform vec4 u_view;\n"     /* content x, y, 1/width, 1/height */ \
    "vec2 picture_point() {\n" \
    "  vec2 unit = (gl_FragCoord.xy - u_view.xy) * u_view.zw;\n" \
    "  return vec2(unit.x * u_pic.x, (1.0 - unit.y) * u_pic.y);\n" \
    "}\n" \
    "bool in_window(vec2 w) {\n" \
    "  return w.x >= 0.0 && w.y >= 0.0 && w.x < u_window.z &&\n" \
    "         w.y < u_window.w;\n" \
    "}\n" \
    /* Height of what the picture shows at a window pixel, and the layer
     * that shows it. */ \
    "float surface(vec2 w, out int layer) {\n" \
    "  layer = 2;\n" \
    "  if (!in_window(w)) return 0.0;\n" \
    "  vec4 relief = texelFetch(u_relief, ivec2(w), 0);\n" \
    "  if (relief.a > 0.5) {\n" \
    "    layer = 1;\n" \
    "    return relief.r * 255.0;\n" \
    "  }\n" \
    "  return relief.g * 255.0;\n" \
    "}\n"

static const char kFieldVersion[] = GLSL_VERSION "#define FIELD\n";
static const char kFieldChunk[] = GLSL_FIELD;

static const char kFieldFragment[] =
    GLSL_VERSION GLSL_ROOM GLSL_FIELD
    "uniform vec4 u_focus;\n"    /* blur per row beyond the sharp band;
                                    the band's half height in rows; maximum
                                    blur; brightness^2 */
    "uniform vec4 u_haze;\n"     /* colour; amount */
    "uniform vec4 u_light;\n"    /* 1 indoors; ambient; key; pool radius */
    "uniform vec4 u_centre;\n"   /* picture column, row the light and the
                                    focus are centred on; map column, row
                                    of the picture's first pixel */
    "uniform vec3 u_backdrop;\n"
    "out vec4 o_colour;\n"
    "float hash(vec2 p) {\n"
    "  vec3 q = fract(vec3(p.xyx) * 0.1031);\n"
    "  q += dot(q, q.yzx + 33.33);\n"
    "  return fract((q.x + q.y) * q.z);\n"
    "}\n"
    "float noise(vec2 p) {\n"
    "  vec2 i = floor(p), f = fract(p);\n"
    "  f = f * f * (3.0 - 2.0 * f);\n"
    "  return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x),\n"
    "             mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0, 1.0)),\n"
    "                 f.x), f.y);\n"
    "}\n"
    /* Nearest within a texel, a seam as wide as one screen pixel between. */
    "vec2 crisp_at(vec2 w, vec2 seam) {\n"
    "  vec2 base = floor(w - 0.5) + 0.5;\n"
    "  vec2 f = clamp((w - base - 0.5) / max(seam, vec2(1e-4)) + 0.5,\n"
    "                 0.0, 1.0);\n"
    "  return (base + f) / u_window.zw;\n"
    "}\n"
    "void main(void) {\n"
    "  vec2 s = picture_point();\n"
    "  vec2 w = s - u_window.xy;\n"
    "  vec2 footprint = fwidth(s);\n"
    "  vec3 haze = u_haze.rgb * u_focus.w;\n"
    "  int layer;\n"
    "  float height = surface(w, layer);\n"
    "  vec3 colour = u_backdrop;\n"
    "  if (in_window(w)) {\n"
    "    colour = texture(u_lower, crisp_at(w, footprint)).rgb;\n"
    "    if (layer == 1) {\n"
    "      vec4 over = texture(u_upper, crisp_at(w, footprint));\n"
    "      colour = over.rgb + (1.0 - over.a) * colour;\n"
    "    }\n"
    "  }\n"
    "  colour = to_linear(colour) * u_focus.w;\n"
    /* The ground under this point. */
    "  vec2 under = s + vec2(0.0, height);\n"
    "  float lit = 1.0;\n"
    "  if (u_rise.w > 0.5) {\n"
    /* What rises throws a shadow east and to the south: a thing as far
     * north-west as it is tall reaches this spot. */
    "    float shade = 0.0;\n"
    "    float reach = min(u_rise.y, 72.0);\n"
    "    for (int i = 1; i <= 16; i++) {\n"
    "      float up = reach * (float(i) - 0.5 * hash(s + float(i))) / 16.0;\n"
    "      int other;\n"
    "      float over = surface(w - vec2(0.72 * up, 1.52 * up), other) -\n"
    "                   (height + up);\n"
    "      shade = max(shade, smoothstep(0.0, 2.0, over) *\n"
    "                         (1.0 - 0.5 * up / reach));\n"
    "    }\n"
    "    lit *= 1.0 - 0.44 * shade;\n"
    /* And darkens the ground at its foot. */
    "    if (height < 0.5) {\n"
    "      int other;\n"
    "      float foot = max(surface(w - vec2(0.0, 2.0), other),\n"
    "                       surface(w - vec2(0.0, 5.0), other) - 3.0);\n"
    "      lit *= 1.0 - 0.24 * smoothstep(0.5, 6.0, foot);\n"
    "    } else {\n"
    /* The light comes from above: bright at a crest, dim at a foot. */
    "      lit *= mix(0.90, 1.07, smoothstep(0.0, 40.0, height));\n"
    "    }\n"
    "  }\n"
    "  if (u_light.x > 0.5) {\n"
    /* Indoors the light is where the party is. */
    "    vec2 away = (under - u_centre.xy) / u_light.w;\n"
    "    lit *= u_light.y + u_light.z / (1.0 + 1.6 * dot(away, away));\n"
    "  } else {\n"
    /* Outdoors clouds drift over, and they keep to the map, not to the
     * picture scrolling over it. */
    "    vec2 drift = (under + u_centre.zw + u_pp.w * vec2(5.0, 2.0)) / 190.0;\n"
    "    float cloud = 0.50 * noise(drift) + 0.28 * noise(drift * 2.1 + 5.0) +\n"
    "                  0.14 * noise(drift * 4.3 + 9.0) +\n"
    "                  0.08 * noise(drift * 8.9 + 2.0);\n"
    "    lit *= u_light.y + u_light.z *\n"
    "                       (1.0 - 0.26 * smoothstep(0.42, 0.78, cloud));\n"
    "  }\n"
    "  colour *= lit;\n"
    /* Depth is counted in rows of ground from the row the party stands on:
     * sharp in a band about it, soft and a little hazy beyond. */
    "  float north = u_centre.y - under.y;\n"
    "  colour = mix(colour, haze,\n"
    "               u_haze.a * smoothstep(40.0, 190.0, north));\n"
    "  float blur = (abs(north) - u_focus.y) * u_focus.x;\n"
    "  o_colour = vec4(colour, clamp(blur, 0.0, u_focus.z));\n"
    "}\n";

/* A staged field: a map whose objects have been drawn. The ground lies flat
 * and what was drawn stands on it, each tile in the upright plane through its
 * object's foot line, and a camera looks along the ground from the south.
 *
 * Seen from infinitely far the scene is the game's picture again, pixel for
 * pixel: a row back and a row up are one row of the picture, as the maps are
 * drawn. The camera stands nearer than that, at u_lens.z, so what is further
 * north is smaller and what stands is seen a little from above. */
#define GLSL_STAGE \
    "uniform vec4 u_lens;\n"     /* centre column; focus row; 1 / reach;
                                    lean */ \
    "uniform vec4 u_ndc;\n" \
    /* Clip position of a point `height` rows above the ground at a picture
     * column and row; `back` sets its depth that many rows further north. */ \
    "vec4 stage_position(vec3 p, float back) {\n" \
    "  float north = u_lens.y - p.z;\n" \
    "  float w = max(1.0 + (north - u_lens.w * p.y) * u_lens.z, 0.26);\n" \
    "  float sx = u_lens.x + (p.x - u_lens.x) / w;\n" \
    "  float sy = u_lens.y - (north + p.y) / w;\n" \
    "  vec2 ndc = vec2(u_ndc.x * sx + u_ndc.y, u_ndc.z * sy + u_ndc.w);\n" \
    /* Depth runs from w = 0.25 to w = 4. */ \
    "  float z = 1.13333 - 0.53333 / max(w + back * u_lens.z, 0.26);\n" \
    "  return vec4(ndc * w, z * w, w);\n" \
    "}\n"

/* Light on a staged field. No sun is thrown over it: the maps are painted
 * with shadows of their own, falling away from the viewer, and a second set
 * would fall the other way. What stands shades the ground at its foot and
 * is brighter towards its top. */
#define GLSL_STAGE_LIGHT \
    "uniform vec4 u_focus;\n"    /* blur per row beyond the sharp band; the
                                    band's half height in rows; maximum
                                    blur; brightness^2 */ \
    "uniform vec4 u_haze;\n"     /* colour; amount */ \
    "uniform vec4 u_light;\n"    /* 1 indoors; ambient; key; pool radius */ \
    "uniform vec4 u_centre;\n"   /* picture column, row the light and the
                                    focus are centred on; map column, row
                                    of the picture's first pixel */ \
    "float hash(vec2 p) {\n" \
    "  vec3 q = fract(vec3(p.xyx) * 0.1031);\n" \
    "  q += dot(q, q.yzx + 33.33);\n" \
    "  return fract((q.x + q.y) * q.z);\n" \
    "}\n" \
    "float noise(vec2 p) {\n" \
    "  vec2 i = floor(p), f = fract(p);\n" \
    "  f = f * f * (3.0 - 2.0 * f);\n" \
    "  return mix(mix(hash(i), hash(i + vec2(1.0, 0.0)), f.x),\n" \
    "             mix(hash(i + vec2(0.0, 1.0)), hash(i + vec2(1.0, 1.0)),\n" \
    "                 f.x), f.y);\n" \
    "}\n" \
    /* Light where the ground point `under`, in picture coordinates, is. */ \
    "float stage_light(vec2 under) {\n" \
    "  if (u_light.x > 0.5) {\n" \
    "    vec2 away = (under - u_centre.xy) / u_light.w;\n" \
    "    return u_light.y + u_light.z / (1.0 + 1.6 * dot(away, away));\n" \
    "  }\n" \
    "  vec2 drift = (under + u_centre.zw + u_pp.w * vec2(5.0, 2.0)) / 190.0;\n" \
    "  float cloud = 0.50 * noise(drift) + 0.28 * noise(drift * 2.1 + 5.0) +\n" \
    "                0.14 * noise(drift * 4.3 + 9.0) +\n" \
    "                0.08 * noise(drift * 8.9 + 2.0);\n" \
    "  return u_light.y + u_light.z *\n" \
    "                     (1.0 - 0.26 * smoothstep(0.42, 0.78, cloud));\n" \
    "}\n" \
    /* Colour and blur of a lit point whose ground point is `under`. */ \
    "vec4 stage_finish(vec3 colour, vec2 under) {\n" \
    "  float north = u_centre.y - under.y;\n" \
    "  colour = mix(colour, u_haze.rgb * u_focus.w,\n" \
    "               u_haze.a * smoothstep(40.0, 190.0, north));\n" \
    "  float blur = (abs(north) - u_focus.y) * u_focus.x;\n" \
    "  return vec4(colour, clamp(blur, 0.0, u_focus.z));\n" \
    "}\n"

/* The ground of a staged field, a ray for every pixel. It is the first
 * thing drawn and it sets the depth: its own, so that what stands down on a
 * floor that lies lower is hidden by the ground in front of it, and none
 * where the ground is open over such a floor. */
static const char kStageGroundFragment[] =
    GLSL_VERSION GLSL_ROOM GLSL_FIELD GLSL_STAGE GLSL_STAGE_LIGHT
    "uniform sampler2D u_soil;\n"
    "uniform vec3 u_backdrop;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 s = picture_point();\n"
    /* The ground point this pixel shows. Above the horizon there is none. */
    "  float up = u_lens.y - s.y;\n"
    "  float k = 1.0 - up * u_lens.z;\n"
    "  vec3 haze = u_haze.rgb * u_focus.w;\n"
    "  gl_FragDepth = 1.0;\n"
    "  if (k < 0.04) {\n"
    "    o_colour = vec4(mix(u_backdrop * u_focus.w, haze, u_haze.a),\n"
    "                    u_focus.z);\n"
    "    return;\n"
    "  }\n"
    "  vec2 g = vec2(u_lens.x + (s.x - u_lens.x) / k, u_lens.y - up / k);\n"
    "  vec2 w = g - u_window.xy;\n"
    "  vec3 colour = u_backdrop;\n"
    "  float lit = 1.0;\n"
    "  bool open = false;\n"
    "  if (in_window(w)) {\n"
    "    vec2 seam = fwidth(g);\n"
    "    vec2 base = floor(w - 0.5) + 0.5;\n"
    "    vec2 f = clamp((w - base - 0.5) / max(seam, vec2(1e-4)) + 0.5,\n"
    "                   0.0, 1.0);\n"
    "    vec4 soil = texture(u_soil, (base + f) / u_window.zw);\n"
    /* At the rim of an opening the ground is not run together with what
     * is left in the opening: that is another thing, not its neighbour. */
    "    if (soil.a < 0.999)\n"
    "      soil = texture(u_soil, (floor(w) + 0.5) / u_window.zw);\n"
    "    colour = soil.rgb;\n"
    "    open = soil.a < 0.5;\n"
    /* Shade at the foot of what stands: the nearer its foot line lies to
     * the north of this point, the darker. */
    "    float shade = 0.0;\n"
    "    for (int i = 1; i <= 9; i++) {\n"
    "      int layer;\n"
    "      float height = surface(w - vec2(0.0, float(i)), layer);\n"
    "      float south = float(i) - height;\n"
    "      if (height > 0.5 && south > -1.0)\n"
    "        shade = max(shade, 1.0 - clamp(south, 0.0, 9.0) / 9.0);\n"
    "    }\n"
    "    lit *= 1.0 - 0.34 * shade * shade;\n"
    "  }\n"
    /* The depth stage_position gives a point of the ground, a row and a
     * half further off: what stands on the ground touches it at its foot
     * and is to win there. */
    "  if (!open)\n"
    "    gl_FragDepth = 0.5 * (1.13333 - 0.53333 /\n"
    "                   max(1.0 / k + 1.5 * u_lens.z, 0.26)) + 0.5;\n"
    "  colour = to_linear(colour) * u_focus.w * lit * stage_light(g);\n"
    "  o_colour = stage_finish(colour, g);\n"
    "}\n";

/* What stands on a staged field: one quad a tile. */
static const char kStageCardVertex[] =
    GLSL_VERSION GLSL_STAGE
    "layout(location = 0) in vec3 a_position;\n"
    "layout(location = 1) in vec4 a_a;\n"
    "layout(location = 2) in vec4 a_b;\n"
    "out vec4 v_a;\n"
    "out vec4 v_b;\n"
    "out vec3 v_world;\n"
    "void main(void) {\n"
    "  gl_Position = stage_position(a_position, 0.0);\n"
    "  v_a = a_a;\n"
    "  v_b = a_b;\n"
    "  v_world = a_position;\n"
    "}\n";

static const char kStageCardFragment[] =
    GLSL_VERSION GLSL_ROOM GLSL_FIELD GLSL_STAGE GLSL_STAGE_LIGHT
    "uniform float u_mask;\n"    /* 1: only what hides a sprite is wanted */
    "in vec4 v_a;\n"             /* window column, row; 1 the upper layer;
                                    then, for a tile seen from the front,
                                    minus one more than the height of its
                                    eaves, or 0 if it has none; for a wall
                                    seen from its side 1 at its near end to
                                    2 at its far end when it faces west, 3
                                    to 4 when it faces east, 5 to 6 when it
                                    faces up */
    "in vec4 v_b;\n"             /* the tile: window x0, y0, x1, y1 */
    "in vec3 v_world;\n"         /* picture column; height; foot row */
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 w = v_a.xy;\n"
    "  vec2 under = vec2(v_world.x, v_world.z);\n"
    /* A side has no picture of its own. It takes the colours of the end of
     * the front it joins, the last tile's width of them and a few rows run
     * together and greyed, so that a beam or a corner post becomes a tone
     * and not a stripe, and stands in the shade: the maps are lit from the
     * south-east, so a wall that faces west is darkest. */
    "  if (v_a.w > 0.5) {\n"
    "    bool top = v_a.w > 4.5;\n"
    "    bool east = !top && v_a.w > 2.5;\n"
    "    float far = v_a.w - (top ? 5.0 : east ? 3.0 : 1.0);\n"
    "    vec4 sum = vec4(0.0);\n"
    "    for (int i = 0; i < 3; i++) {\n"
    "      float aside = top ? 3.0 * float(i - 1)\n"
    "                        : (east ? -3.0 : 3.0) * float(i);\n"
    "      float column = clamp(w.x + aside, v_b.x + 0.5, v_b.z - 0.5) /\n"
    "                     u_window.z;\n"
    "      for (int j = -1; j <= 1; j++) {\n"
    "        float row = clamp(w.y + 2.5 * float(j), v_b.y + 0.5,\n"
    "                          v_b.w - 0.5) / u_window.w;\n"
    "        sum += v_a.z > 0.5 ? texture(u_upper, vec2(column, row))\n"
    "                           : texture(u_lower, vec2(column, row));\n"
    "      }\n"
    "    }\n"
    "    if (sum.a < 4.5) discard;\n"
    "    vec3 tone = to_linear(sum.rgb / sum.a) * u_focus.w;\n"
    "    tone = mix(tone, vec3(dot(tone, vec3(0.30, 0.59, 0.11))), 0.40);\n"
    "    tone *= (top ? mix(0.92, 0.80, far)\n"
    "                 : east ? mix(0.70, 0.58, far) : mix(0.50, 0.38, far)) *\n"
    "            mix(0.80, 1.0, smoothstep(0.0, 14.0, v_world.y));\n"
    "    o_colour = stage_finish(tone * stage_light(under), under);\n"
    "    return;\n"
    "  }\n"
    "  vec2 seam = fwidth(w);\n"
    "  vec2 base = floor(w - 0.5) + 0.5;\n"
    "  vec2 f = clamp((w - base - 0.5) / max(seam, vec2(1e-4)) + 0.5,\n"
    "                 0.0, 1.0);\n"
    /* A tile is cut from its own texels: its neighbour may lie flat. */
    "  vec2 at = clamp(base + f, v_b.xy + 0.5, v_b.zw - 0.5) / u_window.zw;\n"
    "  vec4 texel = v_a.z > 0.5 ? texture(u_upper, at) : texture(u_lower, at);\n"
    "  if (texel.a < 0.5) discard;\n"
    "  if (u_mask > 0.5) {\n"
    "    o_colour = vec4(0.0);\n"
    "    return;\n"
    "  }\n"
    "  vec3 colour = to_linear(texel.rgb / texel.a) * u_focus.w;\n"
    /* The light comes from above: bright at a crest, dim at a foot. */
    "  colour *= mix(0.93, 1.06, smoothstep(0.0, 48.0, v_world.y));\n"
    /* Less of it reaches down between the walls of a pit. */
    "  colour *= mix(0.84, 1.0, smoothstep(-40.0, 0.0, v_world.y));\n"
    /* A roof hangs over its wall and keeps the light off the top of it. */
    "  float below = -v_a.w - 1.0 - v_world.y;\n"
    "  if (v_a.w < -0.5 && below > 0.0)\n"
    "    colour *= mix(0.80, 1.0, smoothstep(0.0, 7.0, below));\n"
    "  colour *= stage_light(under);\n"
    "  o_colour = stage_finish(colour, under);\n"
    "}\n";

/* A staged field's sprites: picture column, height above the ground and
 * picture row of the feet. */
static const char kStageActorVertex[] =
    GLSL_VERSION GLSL_STAGE
    "layout(location = 0) in vec3 a_position;\n"
    "layout(location = 1) in vec4 a_a;\n"
    "layout(location = 2) in vec4 a_b;\n"
    "uniform float u_behind;\n"
    "out vec4 v_a;\n"
    "out vec4 v_b;\n"
    "out vec3 v_world;\n"
    "void main(void) {\n"
    "  gl_Position = stage_position(a_position, u_behind);\n"
    "  v_a = a_a;\n"
    "  v_b = a_b;\n"
    "  v_world = a_position;\n"
    "}\n";

/* A field's billboards: picture column, height above the ground
 * and picture row of the ground, seen as the game sees them. */
static const char kFieldQuadVertex[] =
    GLSL_VERSION
    "layout(location = 0) in vec3 a_position;\n"
    "layout(location = 1) in vec4 a_a;\n"
    "layout(location = 2) in vec4 a_b;\n"
    "uniform vec4 u_ndc;\n"
    "out vec4 v_a;\n"
    "out vec4 v_b;\n"
    "out vec3 v_world;\n"
    "void main(void) {\n"
    "  vec2 picture = vec2(a_position.x, a_position.z - a_position.y);\n"
    "  gl_Position = vec4(u_ndc.x * picture.x + u_ndc.y,\n"
    "                     u_ndc.z * picture.y + u_ndc.w, 0.0, 1.0);\n"
    "  v_a = a_a;\n"
    "  v_b = a_b;\n"
    "  v_world = a_position;\n"
    "}\n";

/* World map billboards: plane x, height above the ground and
 * plane y, seen through the tilted camera. */
static const char kWorldQuadVertex[] =
    GLSL_VERSION GLSL_WORLD
    "layout(location = 0) in vec3 a_position;\n"
    "layout(location = 1) in vec4 a_a;\n"
    "layout(location = 2) in vec4 a_b;\n"
    "uniform vec4 u_ndc;\n"
    "out vec4 v_a;\n"
    "out vec4 v_b;\n"
    "out vec3 v_world;\n"
    "void main(void) {\n"
    /* The eye stands back from the focus and above the ground. */
    "  float east = a_position.x - u_eye.x;\n"
    "  float north = u_eye.y + u_eye.z * u_tilt.y - a_position.z;\n"
    "  float up = a_position.y - u_eye.z * u_tilt.x;\n"
    "  float rise = up * u_tilt.y + north * u_tilt.x;\n"
    "  float w = max(north * u_tilt.y - up * u_tilt.x, 1.0);\n"
    "  float sx = u_tilt.z + u_eye.w * east / w;\n"
    "  float sy = u_tilt.w - u_eye.w * u_stretch * rise / w;\n"
    "  vec2 ndc = vec2(u_ndc.x * sx + u_ndc.y, u_ndc.z * sy + u_ndc.w);\n"
    "  gl_Position = vec4(ndc * w, 0.0, w);\n"
    "  v_a = a_a;\n"
    "  v_b = a_b;\n"
    "  v_world = a_position;\n"
    "}\n";

static const char kBlitVertex[] =
    GLSL_VERSION
    "out vec2 v_uv;\n"
    "void main(void) {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  v_uv = vec2(p.x, 1.0 - p.y);\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

static const char kBlitFragment[] =
    GLSL_VERSION
    "uniform sampler2D u_source;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_colour;\n"
    "void main(void) { o_colour = vec4(texture(u_source, v_uv).rgb, 1.0); }\n";

/* A town in real 3D. Light: a sun at the upper left of the picture
 * (west-north-west, high), as the drawn shading has it, so shadows fall to
 * the right and a little towards the eye; the house fronts keep its light
 * all the same, the sun being mirrored to the south for faces turned away
 * from it. The pictures already hold their light, so it is sparing: sunlight
 * a touch warm, shadow a little darker and cooler with soft edges, and some
 * shade where things stand close. Then haze that turns golden towards the
 * sun, and the blur of a tilted lens above and below the party. */
#define GLSL_TOWN_LIGHT \
    "uniform sampler2DShadow u_shadow;\n" \
    "uniform mat4 u_sun_mvp;\n" \
    "uniform vec3 u_sun;\n"      /* towards the sun */ \
    "uniform vec2 u_shadow_px;\n" /* a map pixel in the sun's map; bias */ \
    "uniform sampler2D u_height;\n" /* the town from straight above */ \
    "uniform vec3 u_top_box;\n"  /* its x0, z0, 1/side */ \
    "uniform vec2 u_top_y;\n"    /* its lowest height and span */ \
    "uniform vec3 u_shade;\n"    /* what shadow leaves of the light */ \
    "uniform vec3 u_sun_colour;\n" \
    "uniform float u_ao;\n" \
    "uniform float u_lit;\n"     /* the frame's brightness, linear */ \
    "uniform vec3 u_eye;\n" \
    "uniform vec4 u_haze;\n"     /* near, far, amount, glow */ \
    "uniform vec3 u_haze_cool;\n" \
    "uniform vec3 u_haze_gold;\n" \
    "uniform vec3 u_glow;\n"     /* the sun's place on the target, reach */ \
    "uniform vec4 u_focus;\n"    /* focus height on the target, band, ramp,\
                                    widest blur in pixels */ \
    "uniform vec2 u_target;\n" \
    "uniform float u_plain;\n"   /* 1: the game's own view, unlit */ \
    "uniform sampler2DShadow u_cast_map;\n" /* the sprites, from the sun */ \
    "uniform mat4 u_cast_mvp;\n" \
    "uniform vec3 u_cast_px;\n"  /* a map pixel; bias; 1 to take it */ \
    "float hash(vec2 p) {\n" \
    "  return fract(sin(dot(p, vec2(12.9898, 78.233))) * 43758.5453);\n" \
    "}\n" \
    /* How much of the sun the sprites leave at p. */ \
    "float cast_by_sprites(vec3 p) {\n" \
    "  if (u_cast_px.z < 0.5) return 1.0;\n" \
    "  vec3 c = (u_cast_mvp * vec4(p, 1.0)).xyz * 0.5 + 0.5;\n" \
    "  if (any(lessThan(c, vec3(0.0))) ||\n" \
    "      any(greaterThan(c, vec3(1.0)))) return 1.0;\n" \
    "  float a = hash(floor(gl_FragCoord.xy) + 3.0) * 6.2832, sum = 0.0;\n" \
    "  for (int i = 0; i < 8; i++) {\n" \
    "    float r = sqrt((float(i) + 0.5) / 8.0) * 1.2 * u_cast_px.x;\n" \
    "    float t = a + float(i) * 2.39996;\n" \
    "    sum += texture(u_cast_map, vec3(c.xy + r * vec2(cos(t), sin(t)),\n" \
    "                                    c.z - u_cast_px.y));\n" \
    "  }\n" \
    "  return sum / 8.0;\n" \
    "}\n" \
    /* How much sun reaches p: soft, a ring of taps a pixel and a half wide,
     * turned per pixel so the edge does not band. */ \
    "float sunlit(vec3 p, vec3 n) {\n" \
    "  vec4 q = u_sun_mvp * vec4(p + n * 0.35, 1.0);\n" \
    "  vec3 c = q.xyz * 0.5 + 0.5;\n" \
    "  float sprites = cast_by_sprites(p + n * 0.35);\n" \
    "  if (any(lessThan(c.xy, vec2(0.0))) ||\n" \
    "      any(greaterThan(c.xy, vec2(1.0)))) return sprites;\n" \
    "  float a = hash(floor(gl_FragCoord.xy)) * 6.2832, sum = 0.0;\n" \
    "  for (int i = 0; i < 12; i++) {\n" \
    "    float r = sqrt((float(i) + 0.5) / 12.0) * 1.6 * u_shadow_px.x;\n" \
    "    float t = a + float(i) * 2.39996;\n" \
    "    sum += texture(u_shadow, vec3(c.xy + r * vec2(cos(t), sin(t)),\n" \
    "                                  c.z - u_shadow_px.y));\n" \
    "  }\n" \
    "  return sum / 12.0 * sprites;\n" \
    "}\n" \
    "float height_at(vec2 xz) {\n" \
    "  return u_top_y.x + (1.0 - texture(u_height,\n" \
    "      (xz - u_top_box.xy) * u_top_box.z).r) * u_top_y.y;\n" \
    "}\n" \
    /* How much higher things stand round the spot just in front of a
     * face: the foot of a wall, the floor between trees. */ \
    "float closeby(vec3 p, vec3 n) {\n" \
    "  vec2 c = p.xz + n.xz * 9.0;\n" \
    "  float a = hash(floor(gl_FragCoord.xy) + 7.0) * 6.2832, occ = 0.0;\n" \
    "  for (int i = 0; i < 12; i++) {\n" \
    "    float r = i < 5 ? 2.5 : 6.0;\n" \
    "    float t = a + float(i) * 2.39996;\n" \
    "    occ += clamp((height_at(c + r * vec2(cos(t), sin(t))) - p.y - 0.75)\n" \
    "                 / 8.0, 0.0, 1.0);\n" \
    "  }\n" \
    "  return occ / 12.0;\n" \
    "}\n" \
    /* Inside a house no sun shines. The room is lit low all over; the
     * daylight that comes in through each window lands on what lies in
     * front of it as a patch the shape of the pane, unless something
     * stands in its way (looked up in the height map); a burning fire
     * warms what is near it, flickering a little. */ \
    "uniform float u_room;\n"    /* 1: a room, lit this way */ \
    "uniform vec3 u_room_ambient;\n" \
    "uniform int u_windows;\n" \
    "uniform vec4 u_window_box[12];\n" /* a pane: x0, x1, y0, y1 */ \
    "uniform vec4 u_window_at[12];\n"  /* its z; its size, 1 a large \
                                           one */ \
    "uniform vec3 u_window_dir;\n" /* the daylight's way into the room */ \
    "uniform vec3 u_window_light;\n" \
    "uniform vec3 u_window_fill;\n" /* the glow round a window: \
                                        strength, reach */ \
    "uniform int u_flames;\n" \
    "uniform vec4 u_flame[12];\n"   /* where, and how far it reaches */ \
    "uniform vec3 u_flame_light;\n" \
    "uniform sampler2D u_lava;\n"  /* r: its glow there; g: it lies there */ \
    "uniform vec4 u_lava_box;\n"   /* x0, z0, 1 / its size; 0: no lava */ \
    "uniform vec4 u_lava_light;\n" /* colour; how high it lies */ \
    "uniform float u_clock;\n" \
    "uniform vec3 u_room_key;\n" /* the light from the front left */ \
    "uniform int u_doors;\n" \
    "uniform vec4 u_door[4];\n"   /* x0, x1, z of its outer end, depth */ \
    "uniform vec4 u_door_floor;\n" /* how high the floor of each lies */ \
    "uniform vec4 u_door_light;\n" /* colour; the opening's height */ \
    "uniform vec2 u_door_cone;\n"  /* how it widens per pixel in; reach */ \
    "const float FRONT_SHADE = 28.0;\n" \
    "float flicker(float i) {\n" \
    "  return 0.92 + 0.05 * sin(u_clock * 7.1 + i * 1.7) +\n" \
    "         0.03 * sin(u_clock * 17.3 + i * 4.1);\n" \
    "}\n" \
    "vec3 door_glow = vec3(0.0);\n" /* light that no dye swallows */ \
    "vec3 roomlight(vec3 p, vec3 n, bool sprite, bool ao) {\n" \
    "  vec3 light = u_room_ambient;\n" \
    /* High from the front left, over the walls: where they or what \
     * stands in the room keep it off, the shade the maps drew there. */ \
    "  if (u_room_key.r > 0.0) {\n" \
    "    float nl = sprite ? u_sun.y : dot(n, u_sun);\n" \
    "    float reach = smoothstep(0.0, 0.12, nl);\n" \
    "    if (reach > 0.0) {\n" \
    "      float sun = sunlit(p, sprite ? vec3(0.0, 0.0, 1.0) : n);\n" \
    /* A figure in the shade along a front wall stays light, the floor \
     * round it dark (user, 2026-12-30): as light as just past the shade. */ \
    "      if (sprite && sun < 1.0)\n" \
    "        sun = max(sun, sunlit(p - vec3(0.0, 0.0, FRONT_SHADE),\n" \
    "                              vec3(0.0, 0.0, 1.0)));\n" \
    /* Where a front wall steps back its corner's shade reaches further in \
     * (map 42, a statue's foot); a wall at the side still shades there. */ \
    "      if (sprite && sun < 1.0)\n" \
    "        sun = max(sun, sunlit(p - vec3(0.0, 0.0, 2.0 * FRONT_SHADE),\n" \
    "                              vec3(0.0, 0.0, 1.0)));\n" \
    /* Of a front wall two floors high (map 1B) the shade is twice as long, \
     * and what lies behind may be a floor higher: seen from that floor. Not \
     * of a wall at the side, whose shade ends a step to the right. */ \
    "      if (sprite && sun < 1.0 &&\n" \
    "          sunlit(p + vec3(FRONT_SHADE, 0.0, 0.0), vec3(0.0, 0.0, 1.0)) < 0.5)\n" \
    "        sun = max(sun, sunlit(p + vec3(0.0, 36.0, -FRONT_SHADE),\n" \
    "                              vec3(0.0, 0.0, 1.0)));\n" \
    "      light += u_room_key * (reach * sun);\n" \
    "    }\n" \
    "  }\n" \
    /* An open door is a light: the daylight falls in through it as a \
     * cone, the doorway full, widening into the room and dying out, so \
     * that it breaks the shade along the front wall there, the same to \
     * both sides; up to the opening's height. */ \
    "  float core = 0.0;\n" \
    "  float over = 0.0;\n" \
    "  for (int i = 0; i < u_doors; i++) {\n" \
    "    vec4 dr = u_door[i];\n" \
    "    float py = p.y - u_door_floor[i];\n" \
    "    dr.z += u_door_floor[i];\n" \
    "    float back = dr.z - p.z;\n" \
    "    if (back < 0.0) continue;\n" \
    /* A way out of a cave (its depth below nought) had the light drawn \
     * on its floor, white: brightest there, the cone round it. */ \
    "    bool bright = dr.w < 0.0;\n" \
    "    dr.w = abs(dr.w);\n" \
    /* A tower's (half a pixel deeper): its light falls in twice as far; on \
     * a carpet (a quarter) it glows yellow too, as the map drew it. */ \
    "    float kind = fract(dr.w);\n" \
    "    dr.w = floor(dr.w);\n" \
    "    bool carpet = kind > 0.1 && kind < 0.4;\n" \
    "    float far = u_door_cone.y * (kind > 0.1 ? 2.0 : 1.0);\n" \
    "    float in_room = max(back - dr.w, 0.0);\n" \
    "    float mid = (dr.x + dr.y) * 0.5;\n" \
    "    float half_w = (dr.y - dr.x) * 0.5 + in_room * u_door_cone.x;\n" \
    "    float soft = 1.5 + in_room * 0.35;\n" \
    "    float cone = 1.0 - smoothstep(half_w - soft, half_w + soft,\n" \
    "                                  abs(p.x - mid));\n" \
    "    float fade = 1.0 - smoothstep(0.0, far, in_room);\n" \
    "    float up = 1.0 - smoothstep(u_door_light.w - 4.0,\n" \
    "                                u_door_light.w + 4.0, py);\n" \
    "    vec3 to = vec3(mid, u_door_light.w * 0.5, dr.z - dr.w) -\n" \
    "              vec3(p.x, py, p.z);\n" \
    "    float facing = sprite ? 1.0 : smoothstep(-0.05, 0.2,\n" \
    "        dot(n, to) * inversesqrt(max(dot(to, to), 1e-4)));\n" \
    "    if (back < dr.w) facing = sprite ? 1.0 : max(facing, n.y);\n" \
    "    if (bright)\n" \
    "      core += (sprite ? 0.15 : max(n.y, 0.0)) * cone * up *\n" \
    "              (1.0 - smoothstep(-dr.w * 0.5, 24.0, back - dr.w));\n" \
    /* To be seen where the room is lit already too. */ \
    "    if (kind > 0.1) over = max(over, cone * fade * up *\n" \
    "        (sprite ? 0.08 : 0.55 * max(facing, n.y)));\n" \
    "    if (carpet) door_glow += mix(vec3(0.16, 0.03, 0.004),\n" \
    "        vec3(0.42, 0.24, 0.05), 1.0 - smoothstep(0.0, dr.w, back)) *\n" \
    "        (cone * up *\n" \
    "        (sprite ? 0.1 : max(n.y, 0.0)) *\n" \
    "        (1.0 - smoothstep(0.0, dr.w + 32.0, back)));\n" \
    "    if (kind > 0.1 && !sprite) facing = max(facing, n.y);\n" \
    "    light += u_door_light.rgb * (cone * fade * up * facing);\n" \
    "  }\n" \
    "  vec3 d = u_window_dir;\n" \
    "  float facing = sprite ? 0.8 : clamp(dot(n, -d), 0.0, 1.0);\n" \
    "  float through = 0.0;\n" \
    "  float glow = 0.0;\n" \
    "  for (int i = 0; i < u_windows; i++) {\n" \
    "    vec4 b = u_window_box[i];\n" \
    /* The pane glows into the room, softly, as far as it reaches. */ \
    "    vec3 c = vec3((b.x + b.y) * 0.5, (b.z + b.w) * 0.5,\n" \
    "                  u_window_at[i].x);\n" \
    "    vec3 l = c - p;\n" \
    "    float d2 = max(dot(l, l), 1e-4);\n" \
    "    vec3 ln = l * inversesqrt(d2);\n" \
    "    float lam = sprite ? 0.6 : clamp(dot(n, ln), 0.0, 1.0);\n" \
    "    glow += u_window_at[i].y * lam * clamp(-ln.z, 0.0, 1.0) /\n" \
    "            (1.0 + d2 / (u_window_fill.y * u_window_fill.y));\n" \
    /* And it lets the daylight in: a patch the pane's shape. */ \
    "    float s = (p.z - u_window_at[i].x) / d.z;\n" \
    "    if (s < 1.0 || facing <= 0.0) continue;\n" \
    "    vec3 q = p - d * s;\n" \
    "    float inside = smoothstep(b.x - 2.0, b.x + 2.0, q.x) *\n" \
    "                   (1.0 - smoothstep(b.y - 2.0, b.y + 2.0, q.x)) *\n" \
    "                   smoothstep(b.z - 2.0, b.z + 2.0, q.y) *\n" \
    "                   (1.0 - smoothstep(b.w - 2.0, b.w + 2.0, q.y));\n" \
    "    if (inside <= 0.0) continue;\n" \
    "    float open = 1.0;\n" \
    "    for (int k = 1; k < 7; k++) {\n" \
    "      vec3 r = mix(p, q, float(k) / 8.0);\n" \
    "      open *= 1.0 - smoothstep(0.5, 2.5, height_at(r.xz) - r.y);\n" \
    "    }\n" \
    "    through += inside * open;\n" \
    "  }\n" \
    "  light += u_window_light * (min(through, 1.0) * facing);\n" \
    "  light += u_window_light * (u_window_fill.x * min(glow, 1.5));\n" \
    "  for (int i = 0; i < u_flames; i++) {\n" \
    "    vec3 l = u_flame[i].xyz - p;\n" \
    "    float d2 = max(dot(l, l), 1e-4);\n" \
    "    float lam = sprite ? 0.8 : 0.25 + 0.75 *\n" \
    "        clamp(dot(n, l) * inversesqrt(d2), 0.0, 1.0);\n" \
    /* A reach below 0 is a blue flame's. */ \
    "    float reach = u_flame[i].w;\n" \
    "    light += (reach < 0.0 ? u_flame_light.bgr * vec3(1.0, 0.9, 0.85)\n" \
    "                          : u_flame_light) *\n" \
    "        (flicker(float(i)) * lam / (1.0 + d2 / (reach * reach)));\n" \
    "  }\n" \
    /* Lava glows red on all that is near it, most on what looks at it. */ \
    "  if (u_lava_box.z > 0.0) {\n" \
    "    float hot = texture(u_lava, (p.xz - u_lava_box.xy) * u_lava_box.zw).r;\n" \
    "    float above = max(p.y - u_lava_light.w, 0.0);\n" \
    "    float look = sprite ? 0.8 : 1.0 - 0.35 * max(n.y, 0.0);\n" \
    "    light += u_lava_light.rgb * (hot * look * exp(-above / 48.0) *\n" \
    "        (0.94 + 0.06 * sin(u_clock * 1.3 + p.x * 0.02)));\n" \
    "  }\n" \
    "  float occ = ao ? max(1.0 - u_ao * closeby(p, n), 0.0) : 1.0;\n" \
    /* Nowhere in a room brighter than in the sun out of doors, but on the \
     * doorstep of a cave's room. */ \
    "  vec3 f = occ * min(light, vec3(1.04 + over)) + 1.1 * core;\n" \
    "  return f * f;\n" \
    "}\n" \
    /* The light on a face, as a factor on linear colour. n is the face's
     * true normal, turned to the eye. */ \
    "vec3 sunshine(vec3 p, vec3 n, bool sprite, bool ao) {\n" \
    "  if (u_room > 0.5) return roomlight(p, n, sprite, ao);\n" \
    "  vec3 front = vec3(u_sun.x, u_sun.y, abs(u_sun.z));\n" \
    "  float nl = sprite ? u_sun.y : dot(n, u_sun);\n" \
    "  float nf = sprite ? u_sun.y : dot(n, front);\n" \
    "  float reach = smoothstep(0.0, 0.12, nl);\n" \
    "  float lit = reach > 0.0 ?\n" \
    "      reach * sunlit(p, sprite ? vec3(0.0, 0.0, 1.0) : n) : 0.0;\n" \
    "  lit += (1.0 - reach) * smoothstep(0.0, 0.12, nf);\n" \
    "  float lam = 0.94 + 0.06 * clamp(max(nl, nf) / u_sun.y, 0.0, 1.0);\n" \
    "  float occ = ao ? max(1.0 - u_ao * closeby(p, n), 0.0) : 1.0;\n" \
    "  vec3 f = lam * occ * mix(u_shade, u_sun_colour, lit);\n" \
    "  return f * f;\n" \
    "}\n" \
    "uniform vec4 u_flash;\n"   /* what is left of it; what is added */ \
    /* The water everything is seen through under the sea, half and half as
     * the game mixes it: one level sheet, whatever is under it, so that its
     * pattern is not drawn out along a wall. Its place on the
     * map and its size; its pattern, which comes back every 32 pixels, goes
     * on past it. No water where the size is zero. */ \
    "uniform sampler2D u_veil;\n" \
    "uniform vec4 u_veil_box;\n" \
    "uniform vec3 u_veil_mix;\n"   /* its share; how high it lies; 1: a \
        * surface, and what stands above it is dry (map CD) */ \
    /* Open water: a surface, all above it dry. Past its picture it goes on \
     * with the nearest 32 pixels: farther in there may be a temple. */ \
    "vec3 through_open_water(vec3 colour, vec3 p) {\n" \
    "  bool dry = p.y > u_veil_mix.y + 0.01;\n" \
    "  vec3 ray = p - u_eye;\n" \
    "  if (ray.y < -1.0) p = u_eye + ray * ((u_veil_mix.y - u_eye.y) / ray.y);\n" \
    "  vec2 at = vec2(p.x, p.z - p.y);\n" \
    "  vec2 w = max(fwidth(at), vec2(1e-4));\n" \
    "  at -= u_veil_box.xy;\n" \
    "  vec2 base = floor(at - 0.5) + 0.5;\n" \
    "  at = base + clamp((at - base - 0.5) / w + 0.5, 0.0, 1.0);\n" \
    "  vec2 last = floor((u_veil_box.zw - 1.0) / 32.0) * 32.0 - 32.0;\n" \
    "  at = mix(at, mod(at - 0.5, 32.0) + 0.5 + last * step(0.0, at),\n" \
    "           vec2(greaterThan(abs(at - u_veil_box.zw * 0.5),\n" \
    "                            u_veil_box.zw * 0.5 - 0.5)));\n" \
    "  vec4 c = textureLod(u_veil, at / u_veil_box.zw, 0.0);\n" \
    "  if (dry) return colour;\n"   /* only now: fwidth needs all pixels */ \
    "  colour = mix(sqrt(max(colour, 0.0)), c.rgb, u_veil_mix.x * c.a);\n" \
    "  return colour * colour;\n" \
    "}\n" \
    "vec3 through_veil(vec3 colour, vec3 p) {\n" \
    "  vec3 ray = p - u_eye;\n" \
    "  if (ray.y < -1.0) p = u_eye + ray * ((u_veil_mix.y - u_eye.y) / ray.y);\n" \
    "  vec2 at = vec2(p.x, p.z - p.y);\n" \
    "  vec2 w = max(fwidth(at), vec2(1e-4));\n" \
    "  at -= u_veil_box.xy;\n" \
    "  vec2 base = floor(at - 0.5) + 0.5;\n" \
    "  at = base + clamp((at - base - 0.5) / w + 0.5, 0.0, 1.0);\n" \
    "  vec2 whole = floor((u_veil_box.zw - 1.0) / 32.0) * 32.0;\n" \
    "  at = mix(at, mod(at - 0.5, whole) + 0.5,\n" \
    "           vec2(greaterThan(abs(at - u_veil_box.zw * 0.5),\n" \
    "                            u_veil_box.zw * 0.5 - 0.5)));\n" \
    "  vec4 c = textureLod(u_veil, at / u_veil_box.zw, 0.0);\n" \
    "  colour = mix(sqrt(max(colour, 0.0)), c.rgb, u_veil_mix.x * c.a);\n" \
    "  return colour * colour;\n" \
    "}\n" \
    "vec4 town_finish(vec3 colour, vec3 p) {\n" \
    "  vec2 at = gl_FragCoord.xy / u_target;\n" \
    "  float blur = 0.0;\n" \
    "  if (u_plain < 0.5) {\n" \
    "    vec2 d = (at - u_glow.xy) * vec2(u_target.x / u_target.y, 1.0);\n" \
    "    float glow = exp(-dot(d, d) / (u_glow.z * u_glow.z));\n" \
    "    float fog = u_haze.z * smoothstep(u_haze.x, u_haze.y,\n" \
    "                                      length(p - u_eye));\n" \
    "    colour = mix(colour, mix(u_haze_cool, u_haze_gold, glow), fog);\n" \
    "    colour += u_haze_gold * (u_haze.w * glow * (0.3 + 0.7 * fog));\n" \
    "    float off = at.y - u_focus.x;\n" \
    "    blur = u_focus.w * (off > 0.0\n" \
    "        ? smoothstep(u_focus.y, u_focus.y + u_focus.z, off)\n" \
    "        : 0.8 * smoothstep(u_focus.y, u_focus.y + u_focus.z, -off));\n" \
    "  }\n" \
    "  if (u_veil_box.z > 0.0)\n" \
    "    colour = u_veil_mix.z > 0.5 ? through_open_water(colour, p)\n" \
    "                                : through_veil(colour, p);\n" \
    "  if (u_flash.x < 1.0 || any(notEqual(u_flash.yzw, vec3(0.0)))) {\n" \
    "    colour = clamp(sqrt(max(colour, 0.0)) * u_flash.x + u_flash.yzw,\n" \
    "                   0.0, 1.0);\n" \
    "    colour *= colour;\n" \
    "  }\n" \
    "  return vec4(colour * u_lit, blur);\n" \
    "}\n"

/* On a map of rooms only the room the game shows is there: a point whose
 * picture pixel lies in a cell of another room is left out, in the scene and
 * in the maps of its light alike. `texel` is the picture pixel. */
#define GLSL_TOWN_HIDE \
    "uniform sampler2D u_hide;\n"   /* a texel a cell, 1: hidden */ \
    "uniform vec3 u_hide_size;\n"   /* cells wide, high; 1 to apply */ \
    "bool hidden_at(vec2 texel) {\n" \
    "  if (u_hide_size.z < 0.5) return false;\n" \
    "  ivec2 c = clamp(ivec2(floor(texel / 16.0)), ivec2(0),\n" \
    "                  ivec2(u_hide_size.xy) - 1);\n" \
    "  return texelFetch(u_hide, c, 0).r > 0.5;\n" \
    "}\n" \
    /* A made-up face (kind 1, or 4: the side of a pit or a terrace) \
     * borrows its picture, perhaps from another room: it is \
     * shown with the room it stands in, by the picture pixel on its own \
     * ray, on either side of it (a side wall stands on a room's edge). */ \
    "bool hidden_face(vec2 texel, bool made, vec3 p) {\n" \
    "  if (!made) return hidden_at(texel);\n" \
    "  vec2 q = vec2(p.x, p.z - p.y);\n" \
    "  return hidden_at(q - vec2(2.0, 0.0)) && hidden_at(q + vec2(2.0, 0.0));\n" \
    "}\n"

static const char kTownVertex[] =
    GLSL_VERSION
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "layout(location = 2) in float a_tex;\n"
    "layout(location = 3) in vec3 a_nrm;\n"
    "layout(location = 4) in float a_kind;\n"
    "uniform mat4 u_mvp;\n"
    "uniform vec3 u_right;\n"
    /* A room's low front rim (64 on its kind): drawn nearer the eye by
     * this share of the way, all of it alike, so that on screen it stays
     * where it is (each point on its own ray, every face as before) but
     * covers a sprite standing on it, as the game's picture does with the
     * beam. xyz the eye, w the share kept (1: as it is). */
    "uniform vec4 u_rim_pull;\n"
    "uniform vec4 u_veil_box;\n"
    "uniform vec3 u_veil_mix;\n"
    "out vec2 v_uv;\n"
    "flat out float v_tex;\n"
    "out vec3 v_n;\n"
    "flat out float v_kind;\n"
    "flat out float v_walk;\n"
    "flat out float v_behind;\n"
    "out vec3 v_wp;\n"
    "out vec3 v_pivot;\n"
    "void main(void) {\n"
    "  v_uv = a_uv;\n"
    "  v_tex = a_tex;\n"
    "  v_n = a_nrm;\n"
    /* Furniture walked over carries 16 on top of its kind, a wall between
     * two rooms 32. */
    "  int k = int(a_kind + 0.5);\n"
    "  v_walk = (k & 16) != 0 ? 1.0 : 0.0;\n"
    "  v_behind = (k & 32) != 0 ? 1.0 : 0.0;\n"
    "  k = k & 15;\n"
    "  v_kind = float(k);\n"
    "  vec3 p = a_pos;\n"
    /* The void under a front rim (11) stands before the row behind the
     * rim. Its top is the rim's foot (z in its normal's y), drawn nearer
     * the eye just as the rim is: on screen it ends where the rim begins,
     * however low the eye looks, the two meeting without a seam. */
    "  bool pull = (int(a_kind + 0.5) & 64) != 0;\n"
    /* On a storey (map 07) that foot is as high as the storey: as far as
     * it lies from its picture row. The lower corners hold 0 there. */
    "  if (k == 11 && a_pos.y > 0.0 && a_nrm.y > 0.0) {\n"
    "    p = vec3(a_pos.x, a_nrm.y - (a_pos.z - a_pos.y), a_nrm.y);\n"
    "    pull = true;\n"
    "  }\n"
    /* Under the sea the land beyond the map is the rock round its caves, as
     * high as their black tops (64); round open water nothing rises. */
    "  if (k == 10 && u_veil_box.z > 0.0 && u_veil_mix.z < 0.5) p += vec3(0.0, 63.5, 64.0);\n"
    /* A tree drawn as a sprite turns round its trunk to the eye. */
    "  bool sprite = k == 7;\n"
    "  if (sprite) {\n"
    "    float off = a_pos.x - a_nrm.x;\n"
    "    p = vec3(a_nrm.x + off * u_right.x, a_pos.y,\n"
    "             a_nrm.z + off * u_right.z);\n"
    "  }\n"
    "  v_wp = p;\n"
    "  v_pivot = sprite ? vec3(a_nrm.x, a_pos.y, a_nrm.z) : p;\n"
    "  vec3 at = p;\n"
    "  if (pull && u_rim_pull.w < 1.0)\n"
    "    at = u_rim_pull.xyz + (p - u_rim_pull.xyz) * u_rim_pull.w;\n"
    "  gl_Position = u_mvp * vec4(at, 1.0);\n"
    "}\n";

static const char kTownFragment[] =
    GLSL_VERSION GLSL_TOWN_LIGHT GLSL_TOWN_HIDE
    "uniform sampler2DArray u_atlas;\n" /* premultiplied */
    "uniform vec2 u_texsize;\n"
    "uniform float u_time;\n"
    "uniform vec4 u_window_uv[12];\n" /* each window's picture */
    "uniform vec4 u_flame_uv[12];\n"
    /* 0: all; 1: all but the furniture walked over; 2: only that. */
    "uniform float u_walk_pass;\n"
    /* x: the map row of the party's feet; y: 1 in a house, where a wall
     * between two rooms is cut down while the party stands behind it. */
    "uniform vec2 u_behind;\n"
    /* What the game draws where no room is shown, as it is cleared. */
    "uniform vec3 u_backdrop;\n"
    /* A wall or the black round the rooms that hides the party from this
     * eye: xyz the party's middle, w how far the hole round it is open; the
     * hole's radius, sharp and faded, and the height it begins at. */
    "uniform vec4 u_party;\n"
    "uniform vec3 u_party_hole;\n"
    "uniform vec3 u_party_eye;\n"
    "in vec2 v_uv;\n"
    "flat in float v_tex;\n"
    "in vec3 v_n;\n"
    "flat in float v_kind;\n"
    "flat in float v_walk;\n"
    "flat in float v_behind;\n"
    "in vec3 v_wp;\n"
    "in vec3 v_pivot;\n"
    "out vec4 o_colour;\n"
    /* Nearest within a texel, a one-pixel seam between texels. `at` is
     * where it samples; the texel it mostly takes is floor(at). */
    "vec4 atlas(vec2 t, float layer, out vec2 at) {\n"
    "  vec2 base = floor(t - 0.5) + 0.5;\n"
    "  vec2 f = clamp((t - base - 0.5) / max(fwidth(t), vec2(1e-4)) + 0.5,\n"
    "                 0.0, 1.0);\n"
    "  at = clamp(base + f, vec2(0.5), u_texsize - 0.5);\n"
    "  return texture(u_atlas, vec3(at / u_texsize, layer));\n"
    "}\n"
    "bool within(vec2 t, vec4 box) {\n"
    "  return all(greaterThanEqual(t, box.xy)) && all(lessThan(t, box.zw));\n"
    "}\n"
    /* Where nothing is: the backdrop, or the sea alone. */
    "vec4 void_there(void) {\n"
    "  vec4 sea = town_finish(vec3(0.0), v_wp);\n"
    "  return vec4(u_veil_box.z > 0.0 ? sea.rgb : u_backdrop, sea.a);\n"
    "}\n"
    "void main(void) {\n"
    "  if (u_walk_pass > 0.5 && (v_walk > 0.5) != (u_walk_pass > 1.5))\n"
    "    discard;\n"
    /* The wall between two rooms, with the party behind it: down to the
     * low rim of a room's front, and up again over a few pixels as the
     * party walks back to it. In its door (the wall is 8 deep) it stands. */
    "  if (v_behind > 0.5 && u_behind.y > 0.5 &&\n"
    "      v_wp.y > 4.0 + clamp((u_behind.x - v_wp.z + 8.0) * 6.0, 0.0, 1e4))\n"
    "    discard;\n"
    "  int kind = int(v_kind + 0.5);\n"
    "  vec3 n = normalize(cross(dFdx(v_wp), dFdy(v_wp)));\n"
    /* Under a room's front rim, where the game draws void (11): the
     * backdrop, standing before the row behind the rim, so that it covers
     * a sprite there as the game's void does. Its normal holds a pixel of
     * the rim, whose room it is shown with. Blurred as a face there would
     * be, which is how the backdrop beside it shows (2026-12-29). */
    "  if (kind == 11) {\n"
    "    if (hidden_at(floor(v_n.xz))) discard;\n"
    "    o_colour = void_there();\n"
    "    return;\n"
    "  }\n"
    /* Land beyond the map: forest far off, under the haze. */
    "  if (kind == 10) {\n"
    "    if (u_veil_box.z > 0.0) { o_colour = void_there(); return; }\n"
    "    vec3 far = vec3(0.018, 0.040, 0.012);\n"
    "    if (u_plain < 0.5)\n"
    "      far *= sunshine(v_wp, vec3(0.0, 1.0, 0.0), false, false);\n"
    "    o_colour = town_finish(far, v_wp);\n"
    "    return;\n"
    "  }\n"
    "  vec2 at;\n"
    "  vec4 c = atlas(v_uv, v_tex, at);\n"
    /* Only now, when what needs its neighbours on screen has been found: a
     * screen of dots on the screen's pixels, more open nearer the party. */
    "  if (u_party.w > 0.0 && v_wp.y > u_party_hole.z) {\n"
    "    vec3 to = u_party.xyz - u_party_eye;\n"
    "    vec3 here = v_wp - u_party_eye;\n"
    "    float far = length(to);\n"
    "    if (dot(here, to) / far < far - 7.0) {\n"
    "      float off = length(normalize(here) - to / far) * far;\n"
    "      float open = u_party.w * (1.0 - smoothstep(u_party_hole.x,\n"
    "                                                 u_party_hole.y, off));\n"
    "      const float dots[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0,\n"
    "          14.0, 6.0, 3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);\n"
    "      ivec2 q = ivec2(gl_FragCoord.xy) & 3;\n"
    "      if (open > (dots[q.y * 4 + q.x] + 0.5) / 16.0) discard;\n"
    "    }\n"
    "  }\n"
    /* The rock round a cave's rooms (12): it always covers. Black, or by a
     * room not shown, it is the backdrop, as the void under a rim. */
    "  if (kind == 12 && (max(c.r, max(c.g, c.b)) < 0.07 ||\n"
    "                     hidden_at(floor(at)))) {\n"
    "    o_colour = void_there();\n"
    "    return;\n"
    "  }\n"
    "  if (c.a < 0.5 || hidden_face(floor(at), kind == 1 || kind == 4, v_wp)) discard;\n"
    /* A side wall of a room not shown may stand in the middle of a cell it
     * shares with the shown one: by the floor it looks on (half a cell on)
     * it is the other room's, and black as the rock round it (81, 42). */
    "  float side = v_wp.x + 10.0 * sign(n.x);\n"
    "  if (kind == 1 && abs(n.x) > 0.9 && hidden_at(vec2(side, v_wp.z)) &&\n"
    "      hidden_at(vec2(side, v_wp.z - v_wp.y))) {\n"
    "    o_colour = void_there();\n"
    "    return;\n"
    "  }\n"
    "  vec3 rgb = c.rgb / c.a;\n"
    "  vec3 lin = rgb * rgb;\n"
    "  if (u_plain < 0.5) {\n"
    "    vec3 light =\n"
    "        sunshine(kind == 7 ? v_pivot : v_wp, n, kind == 7, kind != 7);\n"
    /* In a room the panes are daylight and the flames fire: they keep
     * their drawn colour (the flames a little brighter), whatever light
     * is about; where they are drawn, on their own ray, not where a
     * made-up face borrows their column. */
    "    vec2 t = floor(at);\n"
    "    if (u_room > 0.5 && kind != 7 &&\n"
    "        all(lessThan(abs(vec2(v_wp.x, v_wp.z - v_wp.y) - t - 0.5),\n"
    "                     vec2(1.5)))) {\n"
    "      bool pane = rgb.b >= 0.666 && rgb.b > rgb.r + 0.098 &&\n"
    "                  rgb.g > rgb.r + 0.039;\n"
    "      bool flame = rgb.r >= 0.35 && rgb.r > 2.0 * rgb.g &&\n"
    "                   rgb.r > 3.0 * rgb.b;\n"
    "      for (int i = 0; i < u_windows && pane; i++)\n"
    "        if (within(t, u_window_uv[i])) { light = vec3(1.0); break; }\n"
    "      bool cold = rgb.b > 0.41 && rgb.b > rgb.r + 0.19;\n"
    "      for (int i = 0; i < u_flames && (flame || cold); i++)\n"
    "        if ((u_flame[i].w < 0.0 ? cold : flame) &&\n"
    "            within(t, u_flame_uv[i])) {\n"
    "          light = (u_flame[i].w < 0.0 ? vec3(1.1, 1.25, 1.45)\n"
    "                                      : vec3(1.35, 1.15, 0.95)) *\n"
    "                  flicker(float(i));\n"
    "          break;\n"
    "        }\n"
    "    }\n"
    /* Lava is lit by itself. */
    "    if (u_room > 0.5 && u_lava_box.z > 0.0 && n.y > 0.7 &&\n"
    "        rgb.r > 0.33 && rgb.r > 1.7 * rgb.g && rgb.r > 2.2 * rgb.b &&\n"
    "        texture(u_lava, (v_wp.xz - u_lava_box.xy) * u_lava_box.zw).r > 0.4)\n"
    "      light = max(light, vec3(1.10, 0.96, 0.86));\n"
    "    lin *= light;\n"
    "    lin += door_glow;\n"
    "  }\n"
    "  o_colour = town_finish(lin, v_wp);\n"
    "}\n";

/* The sun's view, for the shadow map, and the view from straight above,
 * for the height map: depth only. Cut-outs let the light by; a tree drawn
 * as a sprite turns to face the sun, so it casts its whole shape. */
static const char kTownDepthVertex[] =
    GLSL_VERSION
    "layout(location = 0) in vec3 a_pos;\n"
    "layout(location = 1) in vec2 a_uv;\n"
    "layout(location = 2) in float a_tex;\n"
    "layout(location = 3) in vec3 a_nrm;\n"
    "layout(location = 4) in float a_kind;\n"
    "uniform mat4 u_mvp;\n"
    "uniform vec3 u_right;\n"
    "out vec2 v_uv;\n"
    "flat out float v_tex;\n"
    "flat out float v_made;\n"
    "out vec3 v_wp;\n"
    "void main(void) {\n"
    "  v_uv = a_uv;\n"
    "  v_tex = a_tex;\n"
    "  int kind = int(a_kind + 0.5) & 15;\n"
    "  v_made = kind == 1 || kind == 4 ? 1.0 : 0.0;\n"
    "  v_wp = a_pos;\n"
    /* The void under a front rim (11) and the rock round a cave's rooms
     * (12) throw no shadow, stand for nothing seen from above. */
    "  if (int(a_kind + 0.5) == 11 || int(a_kind + 0.5) == 12) {\n"
    "    gl_Position = vec4(0.0, 0.0, 2.0, 1.0);\n"
    "    return;\n"
    "  }\n"
    "  vec3 p = a_pos;\n"
    "  if (int(a_kind + 0.5) == 7) {\n"
    "    float off = a_pos.x - a_nrm.x;\n"
    "    p = vec3(a_nrm.x + off * u_right.x, a_pos.y,\n"
    "             a_nrm.z + off * u_right.z);\n"
    "  }\n"
    "  gl_Position = u_mvp * vec4(p, 1.0);\n"
    "}\n";

static const char kTownDepthFragment[] =
    GLSL_VERSION GLSL_TOWN_HIDE
    "uniform sampler2DArray u_atlas;\n"
    "uniform vec2 u_texsize;\n"
    "in vec2 v_uv;\n"
    "flat in float v_tex;\n"
    "flat in float v_made;\n"
    "in vec3 v_wp;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 t = clamp(v_uv, vec2(0.0), u_texsize - vec2(0.001));\n"
    "  if (texelFetch(u_atlas, ivec3(ivec2(floor(t)), int(v_tex + 0.5)),\n"
    "                 0).a < 0.5 ||\n"
    "      hidden_face(floor(t), v_made > 0.5, v_wp)) discard;\n"
    "  o_colour = vec4(0.0);\n"
    "}\n";

/* The party and the townsfolk: each standing upright on its feet, lit
 * where it stands. a: picture column, row; b: its texels' bounds. */
static const char kTownActorVertex[] =
    GLSL_VERSION
    "layout(location = 0) in vec3 a_position;\n"
    "layout(location = 1) in vec4 a_a;\n"
    "layout(location = 2) in vec4 a_b;\n"
    "uniform mat4 u_mvp;\n"
    "out vec4 v_a;\n"
    "out vec4 v_b;\n"
    "out vec3 v_wp;\n"
    "void main(void) {\n"
    "  gl_Position = u_mvp * vec4(a_position, 1.0);\n"
    "  v_a = a_a;\n"
    "  v_b = a_b;\n"
    "  v_wp = a_position;\n"
    "}\n";

static const char kTownActorFragment[] =
    GLSL_VERSION GLSL_TOWN_LIGHT
    "uniform sampler2D u_actors;\n"
    "uniform vec4 u_cast;\n"
    "in vec4 v_a;\n"
    "in vec4 v_b;\n"
    "in vec3 v_wp;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 p = v_a.xy;\n"
    "  vec2 base = floor(p - 0.5) + 0.5;\n"
    "  vec2 f = clamp((p - base - 0.5) / max(fwidth(p), vec2(1e-4)) + 0.5,\n"
    "                 0.0, 1.0);\n"
    "  vec2 q = clamp(base + f, v_b.xy, v_b.zw);\n"
    "  vec4 c = texture(u_actors, (q - u_cast.xy) * u_cast.zw);\n"
    "  if (c.a < 0.5) discard;\n"
    "  vec3 rgb = c.rgb / c.a;\n"
    "  vec3 lin = rgb * rgb;\n"
    "  if (u_plain < 0.5)\n"
    "    lin *= sunshine(v_wp, vec3(0.0, 0.0, 1.0), true, false);\n"
    "  lin += door_glow;\n"
    /* A pillar's faces that look aside: a shade darker. */
    "  lin *= 1.0 - v_a.z;\n"
    "  o_colour = town_finish(lin, v_wp);\n"
    "}\n";

/* The shade on the ground right under a sprite's feet, where little light
 * gets in from any side; multiplies what is there. a: across and along an
 * ellipse, -1..1; b.x: how dark its middle is. */
static const char kTownContactFragment[] =
    GLSL_VERSION
    "in vec4 v_a;\n"
    "in vec4 v_b;\n"
    "in vec3 v_wp;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  float r = length(v_a.xy);\n"
    "  if (r >= 1.0) discard;\n"
    "  float k = v_b.x * (1.0 - smoothstep(0.25, 1.0, r));\n"
    "  o_colour = vec4(vec3(1.0 - k), 1.0);\n"
    "}\n";

/* The same sprites turned to face the sun, depth only, for their shadows. */
static const char kTownCastFragment[] =
    GLSL_VERSION
    "uniform sampler2D u_actors;\n"
    "uniform vec4 u_cast;\n"
    "in vec4 v_a;\n"
    "in vec4 v_b;\n"
    "in vec3 v_wp;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 q = clamp(floor(v_a.xy) + 0.5, v_b.xy, v_b.zw);\n"
    "  if (texture(u_actors, (q - u_cast.xy) * u_cast.zw).a < 0.5) discard;\n"
    "  o_colour = vec4(0.0);\n"
    "}\n";

/* ---- resources ------------------------------------------------------ */

static GLuint Compile(GLenum type, const char *const *parts, int count,
                      const char *name) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, count, parts, NULL);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        char log[400];
        GLsizei length = 0;
        glGetShaderInfoLog(shader, (GLsizei)sizeof log, &length, log);
        log[sizeof log - 1] = '\0';
        SetError("%s %s shader: %s", name,
                 type == GL_VERTEX_SHADER ? "vertex" : "fragment",
                 length > 0 ? log : "no driver log");
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

/* A fragment shader may come in parts, the first of which opens with the
 * version. */
static bool LinkParts(Program *program, const char *vertex,
                      const char *const *fragment, int count,
                      const char *name) {
    const GLuint vs = Compile(GL_VERTEX_SHADER, &vertex, 1, name);
    const GLuint fs =
        vs ? Compile(GL_FRAGMENT_SHADER, fragment, count, name) : 0;
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        return false;
    }
    program->id = glCreateProgram();
    glAttachShader(program->id, vs);
    glAttachShader(program->id, fs);
    glLinkProgram(program->id);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = GL_FALSE;
    glGetProgramiv(program->id, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        char log[400];
        GLsizei length = 0;
        glGetProgramInfoLog(program->id, (GLsizei)sizeof log, &length, log);
        log[sizeof log - 1] = '\0';
        SetError("%s program: %s", name, length > 0 ? log : "no driver log");
        glDeleteProgram(program->id);
        program->id = 0;
        return false;
    }
    return true;
}

static bool Link(Program *program, const char *vertex, const char *fragment,
                 const char *name) {
    return LinkParts(program, vertex, &fragment, 1, name);
}

static GLint Uniform(const Program *program, const char *name) {
    return glGetUniformLocation(program->id, name);
}

static void Set1i(const Program *p, const char *n, int v) {
    glUniform1i(Uniform(p, n), v);
}
static void Set1f(const Program *p, const char *n, float v) {
    glUniform1f(Uniform(p, n), v);
}
static void Set2f(const Program *p, const char *n, float x, float y) {
    glUniform2f(Uniform(p, n), x, y);
}
static void Set3f(const Program *p, const char *n, const float v[3]) {
    glUniform3f(Uniform(p, n), v[0], v[1], v[2]);
}
static void Set4f(const Program *p, const char *n, float x, float y,
                  float z, float w) {
    glUniform4f(Uniform(p, n), x, y, z, w);
}

static void DestroyTarget(Target *target) {
    if (target->framebuffer) glDeleteFramebuffers(1, &target->framebuffer);
    if (target->texture) glDeleteTextures(1, &target->texture);
    memset(target, 0, sizeof *target);
}

static bool CreateTarget(Target *target, int width, int height,
                         GLint internal_format, GLenum type, bool mipmaps) {
    DestroyTarget(target);
    target->width = width;
    target->height = height;
    glGenTextures(1, &target->texture);
    glBindTexture(GL_TEXTURE_2D, target->texture);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_format, width, height, 0,
                 GL_RGBA, type, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                    mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (mipmaps)
        glGenerateMipmap(GL_TEXTURE_2D);
    glGenFramebuffers(1, &target->framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, target->texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        SetError("render target %dx%d is incomplete", width, height);
        return false;
    }
    return true;
}

static bool EnsureTargets(int width, int height) {
    if (s_gl.width == width && s_gl.height == height)
        return true;
    s_gl.width = s_gl.height = 0;
    if (!CreateTarget(&s_gl.scene_back, width, height, GL_RGBA16F,
                      GL_HALF_FLOAT, true) ||
        !CreateTarget(&s_gl.scene, width, height, GL_RGBA16F,
                      GL_HALF_FLOAT, true) ||
        !CreateTarget(&s_gl.output, width, height, GL_RGBA8,
                      GL_UNSIGNED_BYTE, false))
        return false;
    /* Sprites of a staged field are tested against what stands. */
    if (!s_gl.depth)
        glGenRenderbuffers(1, &s_gl.depth);
    glBindRenderbuffer(GL_RENDERBUFFER, s_gl.depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width,
                          height);
    const GLuint with_depth[2] = {s_gl.scene_back.framebuffer,
                                  s_gl.scene.framebuffer};
    for (int i = 0; i < 2; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, with_depth[i]);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                  GL_RENDERBUFFER, s_gl.depth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
            GL_FRAMEBUFFER_COMPLETE) {
            SetError("scene depth %dx%d is incomplete", width, height);
            return false;
        }
    }
    for (int level = 0; level < BLOOM_LEVELS; level++) {
        int w = width >> (level + 1), h = height >> (level + 1);
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        if (!CreateTarget(&s_gl.bloom[level], w, h, GL_RGBA16F,
                          GL_HALF_FLOAT, false))
            return false;
    }
    s_gl.width = width;
    s_gl.height = height;
    return true;
}

static const char kTownFarFragment[] =
    GLSL_VERSION
    "uniform sampler2D u_source;\n"
    "uniform vec4 u_place;\n"      /* target -> its pixels: scale, offset */
    "uniform vec4 u_finish;\n"     /* its size, light, blur */
    "uniform vec4 u_flash;\n"
    "in vec2 v_uv;\n"
    "out vec4 o_colour;\n"
    "void main(void) {\n"
    "  vec2 p = v_uv * u_place.xy + u_place.zw;\n"
    /* Sharp pixels with an even edge between them. */
    "  vec2 w = max(fwidth(p), vec2(1e-4));\n"
    "  vec2 q = floor(p - 0.5) + 0.5 +\n"
    "      clamp((fract(p - 0.5) - 0.5) / w + 0.5, 0.0, 1.0);\n"
    "  vec3 c = texture(u_source, q / u_finish.xy).rgb;\n"
    "  c = clamp(c * u_flash.x + u_flash.yzw, 0.0, 1.0);\n"
    "  o_colour = vec4(c * c * u_finish.z, u_finish.w);\n"
    "}\n";

static bool EnsureReady(void) {
    if (s_gl.ready) return true;
    if (s_gl.failed) return false;
    s_gl.failed = true;

    const char *const actor[] = {kVersion, kRoomChunk, kActorFragment};
    const char *const world_actor[] = {
        kWorldVersion, kRoomChunk, kWorldChunk, kActorFragment,
    };
    const char *const field_actor[] = {
        kFieldVersion, kRoomChunk, kFieldChunk, kActorFragment,
    };
    if (!Link(&s_gl.background, kFullscreenVertex, kBackgroundFragment,
              "background") ||
        !Link(&s_gl.reflection, kQuadVertex, kReflectionFragment,
              "reflection") ||
        !LinkParts(&s_gl.actor, kQuadVertex, actor, 3, "actor") ||
        !Link(&s_gl.focus, kFullscreenVertex, kFocusFragment, "focus") ||
        !Link(&s_gl.down, kFullscreenVertex, kDownFragment, "bloom down") ||
        !Link(&s_gl.up, kFullscreenVertex, kUpFragment, "bloom up") ||
        !Link(&s_gl.final, kFullscreenVertex, kFinalFragment, "final") ||
        !Link(&s_gl.blit, kBlitVertex, kBlitFragment, "blit") ||
        !Link(&s_gl.town_far, kBlitVertex, kTownFarFragment, "town far") ||
        !Link(&s_gl.plane_bake, kFullscreenVertex, kPlaneBakeFragment,
              "plane bake") ||
        !Link(&s_gl.ground, kFullscreenVertex, kGroundFragment, "ground") ||
        !LinkParts(&s_gl.world_actor, kWorldQuadVertex, world_actor, 4,
                   "world actor") ||
        !Link(&s_gl.field, kFullscreenVertex, kFieldFragment, "field") ||
        !LinkParts(&s_gl.field_actor, kFieldQuadVertex, field_actor, 4,
                   "field actor") ||
        !Link(&s_gl.stage_ground, kFullscreenVertex, kStageGroundFragment,
              "stage ground") ||
        !Link(&s_gl.stage_card, kStageCardVertex, kStageCardFragment,
              "stage card") ||
        !LinkParts(&s_gl.stage_actor, kStageActorVertex, field_actor, 4,
                   "stage actor"))
        return false;

    glGenVertexArrays(1, &s_gl.empty_vao);
    glGenVertexArrays(1, &s_gl.quad_vao);
    glGenBuffers(1, &s_gl.quad_vbo);
    glBindVertexArray(s_gl.quad_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_gl.quad_vbo);
    const GLsizei stride = QUAD_FLOATS * (GLsizei)sizeof(float);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void *)0);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride,
                          (void *)(3 * sizeof(float)));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride,
                          (void *)(7 * sizeof(float)));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glBindVertexArray(0);

    glGenTextures(3, s_gl.texture);
    for (int i = 0; i < 3; i++) {
        glBindTexture(GL_TEXTURE_2D, s_gl.texture[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    s_gl.failed = false;
    s_gl.ready = true;
    EnsureTownPrograms();
    return true;
}

void Lufia2Hd2dGlShutdown(void) {
    if (!s_gl.ready && !s_gl.failed)
        return;
    Program *programs[] = {
        &s_gl.background, &s_gl.reflection, &s_gl.actor,
        &s_gl.focus, &s_gl.down, &s_gl.up, &s_gl.final, &s_gl.blit,
        &s_gl.plane_bake, &s_gl.ground, &s_gl.world_actor, &s_gl.field,
        &s_gl.field_actor, &s_gl.stage_ground, &s_gl.stage_card,
        &s_gl.stage_actor,
    };
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++)
        if (programs[i]->id) glDeleteProgram(programs[i]->id);
    Program *town_programs[] = {&s_gl.town, &s_gl.town_depth,
                                &s_gl.town_actor, &s_gl.town_cast,
                                &s_gl.town_contact, &s_gl.town_far};
    for (size_t i = 0; i < 5; i++)
        if (town_programs[i]->id) glDeleteProgram(town_programs[i]->id);
    DropTown();
    DropTownExtras();
    DestroyTarget(&s_gl.scene_back);
    DestroyTarget(&s_gl.scene);
    DestroyTarget(&s_gl.output);
    DestroyTarget(&s_gl.plane);
    for (int level = 0; level < BLOOM_LEVELS; level++)
        DestroyTarget(&s_gl.bloom[level]);
    if (s_gl.plane_tiles) {
        const GLuint textures[4] = {
            s_gl.plane_tiles, s_gl.plane_chars, s_gl.plane_palette,
            s_gl.plane_terrain,
        };
        glDeleteTextures(4, textures);
    }
    if (s_gl.field_lower) {
        const GLuint textures[3] = {
            s_gl.field_lower, s_gl.field_upper, s_gl.field_relief,
        };
        glDeleteTextures(3, textures);
    }
    if (s_gl.field_soil) glDeleteTextures(1, &s_gl.field_soil);
    if (s_gl.depth) glDeleteRenderbuffers(1, &s_gl.depth);
    free(s_gl.cards);
    if (s_gl.texture[0]) glDeleteTextures(3, s_gl.texture);
    if (s_gl.far_texture) glDeleteTextures(1, &s_gl.far_texture);
    if (s_gl.quad_vbo) glDeleteBuffers(1, &s_gl.quad_vbo);
    if (s_gl.quad_vao) glDeleteVertexArrays(1, &s_gl.quad_vao);
    if (s_gl.empty_vao) glDeleteVertexArrays(1, &s_gl.empty_vao);
    memset(&s_gl, 0, sizeof s_gl);
}

static void Upload(const Lufia2Hd2dScene *scene) {
    const struct { const uint8_t *pixels; unsigned width, height; }
        pictures[3] = {
            {scene->background, scene->width, scene->height},
            {scene->actors, scene->actors_width, scene->actors_height},
            {scene->interface, scene->width, scene->height},
        };
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    for (int i = 0; i < 3; i++) {
        glBindTexture(GL_TEXTURE_2D, s_gl.texture[i]);
        if (s_gl.texture_width[i] != pictures[i].width ||
            s_gl.texture_height[i] != pictures[i].height)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                         (GLsizei)pictures[i].width,
                         (GLsizei)pictures[i].height, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, pictures[i].pixels);
        else
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                            (GLsizei)pictures[i].width,
                            (GLsizei)pictures[i].height, GL_RGBA,
                            GL_UNSIGNED_BYTE, pictures[i].pixels);
        s_gl.texture_width[i] = pictures[i].width;
        s_gl.texture_height[i] = pictures[i].height;
    }
}

/* ---- staging -------------------------------------------------------- */

typedef struct Stage {
    const Hd2dLook *look;
    float centre_x;              /* picture column of the optical axis */
    float wall_z;
    float camera[3];
    float lens[2];
    float zoom;
    float focus_row, focus_half;
    float light_x, light_z, light_radius;
} Stage;

static const Hd2dLook *LookFor(uint8_t background_id) {
    const size_t count = sizeof kLooks / sizeof kLooks[0];
    /* An id outside the table gets the plain cave staging. */
    return &kLooks[background_id < count ? background_id : 0x0bu];
}

/* Depth at which the floor shows on a picture row of the reference view. */
static float RowDepth(const Stage *stage, float row) {
    const float base = stage->look->wall_base + 1.0f;
    if (row < base) row = base;
    return kFocal * kEye / (row - kHorizon);
}

static float PoolLight(const Stage *stage, float x, float z) {
    const float dx = (x - stage->light_x) / stage->light_radius;
    const float dz = (z - stage->light_z) / stage->light_radius;
    return 0.62f + 0.78f / (1.0f + 1.5f * (dx * dx + dz * dz));
}

/* The room is staged by who stands in it: nearest and farthest foot, the
 * middle of the light. A fighter that is hit or falls blinks, there one
 * picture and gone the next, and the whole room would blink along in focus,
 * light and lens (user, 2026-12-30: "flitst het hele scherm als ik bv. een
 * vijand dood"). So the fullest cast of the last half second counts, and what
 * changes for good comes over gradually. */
static void SettleStage(const Lufia2Hd2dScene *scene,
                        const Lufia2Hd2dView *view, unsigned standing,
                        float cast[4]) {
    enum { WAIT = 30 };
    static float target[4], now[4];
    static unsigned most, background;
    static uint32_t full, seen;
    const uint32_t frames = scene->serial - seen;
    const bool anew = frames > WAIT || background != scene->background_id ||
                      view->intro < 1.0f;
    if (anew || standing >= most || scene->serial - full > WAIT) {
        memcpy(target, cast, sizeof target);
        most = standing;
        full = scene->serial;
    }
    const float step = anew ? 1.0f : 1.0f - powf(0.88f, (float)frames);
    for (int i = 0; i < 4; i++)
        cast[i] = now[i] = anew ? target[i]
                                : now[i] + (target[i] - now[i]) * step;
    seen = scene->serial;
    background = scene->background_id;
}

static void BuildStage(const Lufia2Hd2dScene *scene,
                       const Lufia2Hd2dView *view, Stage *stage) {
    stage->look = LookFor(scene->background_id);
    stage->centre_x = (float)scene->native_x + 128.0f;
    stage->wall_z = kFocal * kEye / (stage->look->wall_base - kHorizon);

    /* Everyone who stands on the floor is in focus and shares the light. */
    float near_row = 0.0f, far_row = 1e9f, sum_x = 0.0f, sum_z = 0.0f;
    unsigned standing = 0;
    for (unsigned i = 0; i < scene->actor_count; i++) {
        const Lufia2Hd2dActor *actor = &scene->actor[i];
        if (actor->kind == LUFIA2_HD2D_ACTOR_FLOATER)
            continue;
        const float foot = (float)actor->foot;
        const float z = RowDepth(stage, foot);
        if (foot > near_row) near_row = foot;
        if (foot < far_row) far_row = foot;
        sum_x += ((float)(actor->x0 + actor->x1) * 0.5f - stage->centre_x) *
                 z / kFocal;
        sum_z += z;
        standing++;
    }
    if (!standing) {
        near_row = 168.0f;
        far_row = 104.0f;
        sum_x = 0.0f;
        sum_z = RowDepth(stage, 136.0f);
        standing = 1;
    }
    float cast[4] = {near_row, far_row, sum_x / (float)standing,
                     sum_z / (float)standing};
    SettleStage(scene, view, standing, cast);
    near_row = cast[0];
    far_row = cast[1];
    stage->focus_row = (near_row + far_row) * 0.5f;
    stage->focus_half = (near_row - far_row) * 0.5f + 14.0f;
    stage->light_x = cast[2];
    stage->light_z = cast[3];
    stage->light_radius = 1.25f * 128.0f * stage->light_z / kFocal;

    /* The camera arrives from behind and above, then only breathes. Its
     * lens follows it -- shifted for sideways travel, lengthened as it backs
     * away -- so the nearest standing row never moves on screen: that is the
     * row the interface is laid out against. Everything behind it slides
     * and swells into place. */
    const float away = 1.0f - (view->intro < 0.0f ? 0.0f
                               : view->intro > 1.0f ? 1.0f : view->intro);
    const float arrive = away * away * away;
    const float t = (float)view->time;
    const float reach = RowDepth(stage, near_row);
    stage->camera[0] =
        reach * (-0.080f * arrive + 0.0075f * sinf(t * 0.37f));
    stage->camera[1] =
        reach * (0.055f * arrive + 0.0030f * sinf(t * 0.29f + 1.3f));
    stage->camera[2] =
        reach * (-0.260f * arrive + 0.0055f * sinf(t * 0.23f + 2.1f));
    stage->zoom = (reach - stage->camera[2]) / reach;
    stage->lens[0] = kFocal * stage->camera[0] / reach;
    stage->lens[1] = -kFocal * stage->camera[1] / reach;
}

static float *PutVertex(float *out, float x, float y, float z,
                        const float a[4], const float b[4]) {
    out[0] = x;
    out[1] = y;
    out[2] = z;
    memcpy(out + 3, a, 4 * sizeof(float));
    memcpy(out + 7, b, 4 * sizeof(float));
    return out + QUAD_FLOATS;
}

/* Two triangles from four corners given in strip order. */
static float *PutQuad(float *out, const float corner[4][3],
                      const float a[4][4], const float b[4]) {
    static const int kOrder[QUAD_VERTICES] = {0, 1, 2, 2, 1, 3};
    for (int i = 0; i < QUAD_VERTICES; i++) {
        const int c = kOrder[i];
        out = PutVertex(out, corner[c][0], corner[c][1], corner[c][2],
                        a[c], b);
    }
    return out;
}

/* World position of a picture point lying in the upright plane at `z`. */
static void Upright(const Stage *stage, float column, float row, float z,
                    float out[3]) {
    out[0] = (column - stage->centre_x) * z / kFocal;
    out[1] = -(row - kHorizon) * z / kFocal;
    out[2] = z;
}

static int ByDepth(const void *a, const void *b) {
    const Lufia2Hd2dActor *x = *(const Lufia2Hd2dActor *const *)a;
    const Lufia2Hd2dActor *y = *(const Lufia2Hd2dActor *const *)b;
    return (x->foot > y->foot) - (x->foot < y->foot);
}

typedef struct Batches {
    float reflections[MAX_QUADS * QUAD_VERTICES * QUAD_FLOATS];
    float actors[MAX_QUADS * QUAD_VERTICES * QUAD_FLOATS];
    int reflection_vertices, actor_vertices;
} Batches;

static void BuildBatches(const Lufia2Hd2dScene *scene, const Stage *stage,
                         Batches *batches) {
    const Lufia2Hd2dActor *order[LUFIA2_HD2D_MAX_ACTORS];
    for (unsigned i = 0; i < scene->actor_count; i++)
        order[i] = &scene->actor[i];
    /* Far to near: nearer billboards paint over farther ones. */
    qsort(order, scene->actor_count, sizeof order[0], ByDepth);

    float *reflection = batches->reflections;
    float *billboard = batches->actors;

    for (unsigned i = 0; i < scene->actor_count; i++) {
        const Lufia2Hd2dActor *actor = order[i];
        const float x0 = (float)actor->x0, x1 = (float)actor->x1;
        const float y0 = (float)actor->y0, y1 = (float)actor->y1;
        const float foot = (float)actor->foot;
        const float z = RowDepth(stage, foot);
        const float box[4] = {x0, y0, x1, y1};
        const bool floater = actor->kind == LUFIA2_HD2D_ACTOR_FLOATER;

        float ground[3];
        Upright(stage, (x0 + x1) * 0.5f, foot, z, ground);
        const float pool = PoolLight(stage, ground[0], z);

        /* One texel of margin so the edge filter has something to fade to;
         * the fragment stage clips back to the box. */
        {
            const float columns[2] = {x0 - 1.0f, x1 + 1.0f};
            const float rows[2] = {y0 - 1.0f, y1 + 1.0f};
            float corner[4][3], a[4][4];
            for (int c = 0; c < 4; c++) {
                const float column = columns[c & 1], row = rows[c >> 1];
                Upright(stage, column, row, z, corner[c]);
                a[c][0] = column;
                a[c][1] = row;
                a[c][2] = floater ? 1.0f : 0.0f;
                a[c][3] = pool;
            }
            const float clip[4] = {x0 - 0.5f, y0 - 0.5f, x1 + 0.5f,
                                   y1 + 0.5f};
            billboard = PutQuad(billboard, corner, a, clip);
        }
        /* Whoever is drawn up against the backdrop has no floor underfoot
         * to be mirrored in. */
        if (floater || foot < stage->look->wall_base - 2.0f)
            continue;

        const float scale = z / kFocal;
        const float height = (foot - y0) * scale;

        /* Reflection: the billboard mirrored in the floor plane. */
        if (stage->look->reflect > 0.0f) {
            static const float kDepth[2] = {0.0f, 0.8f};
            const float columns[2] = {x0 - 1.0f, x1 + 1.0f};
            float corner[4][3], a[4][4];
            for (int c = 0; c < 4; c++) {
                const float column = columns[c & 1], depth = kDepth[c >> 1];
                corner[c][0] = (column - stage->centre_x) * scale;
                corner[c][1] = -kEye - height * depth;
                corner[c][2] = z;
                a[c][0] = column;
                a[c][1] = foot - (foot - y0) * depth;
                a[c][2] = depth / kDepth[1];
                a[c][3] = stage->look->reflect;
            }
            reflection = PutQuad(reflection, corner, a, box);
        }
    }
    batches->reflection_vertices =
        (int)((reflection - batches->reflections) / QUAD_FLOATS);
    batches->actor_vertices =
        (int)((billboard - batches->actors) / QUAD_FLOATS);
}

/* ---- passes --------------------------------------------------------- */

/* Picture coordinates to clip space and back, through the content
 * rectangle. */
static void SetNdc(const Program *program, const Lufia2Hd2dScene *scene,
                   const Lufia2Hd2dView *view) {
    Set4f(program, "u_ndc",
          2.0f * (float)view->content_width /
              ((float)scene->width * (float)view->drawable_width),
          2.0f * (float)view->content_x / (float)view->drawable_width - 1.0f,
          -2.0f * (float)view->content_height /
              ((float)scene->height * (float)view->drawable_height),
          2.0f * (float)(view->content_y + view->content_height) /
              (float)view->drawable_height - 1.0f);
    Set4f(program, "u_view", (float)view->content_x, (float)view->content_y,
          1.0f / (float)view->content_width,
          1.0f / (float)view->content_height);
}

static void SetCast(const Program *program, const Lufia2Hd2dScene *scene) {
    Set4f(program, "u_cast", (float)scene->actors_x, (float)scene->actors_y,
          1.0f / (float)scene->actors_width,
          1.0f / (float)scene->actors_height);
}

static void SetRoom(const Program *program, const Lufia2Hd2dScene *scene,
                    const Stage *stage, const Lufia2Hd2dView *view) {
    Set4f(program, "u_pic", (float)scene->width, (float)scene->height,
          1.0f / (float)scene->width, 1.0f / (float)scene->height);
    Set4f(program, "u_proj", kFocal, stage->centre_x, kHorizon, kEye);
    Set4f(program, "u_cam", stage->camera[0], stage->camera[1],
          stage->camera[2], stage->wall_z);
    Set4f(program, "u_pp", stage->lens[0], stage->lens[1],
          stage->look->wall_base, (float)view->time);
    Set1f(program, "u_zoom", stage->zoom);
    SetCast(program, scene);
    SetNdc(program, scene, view);
}

static void Bind(int unit, GLuint texture) {
    glActiveTexture((GLenum)(GL_TEXTURE0 + unit));
    glBindTexture(GL_TEXTURE_2D, texture);
}

static void DrawBatch(const Program *program, const float *vertices,
                      int count) {
    if (!count)
        return;
    glUseProgram(program->id);
    glBindVertexArray(s_gl.quad_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_gl.quad_vbo);
    glBufferData(GL_ARRAY_BUFFER,
                 (GLsizeiptr)((size_t)count * QUAD_FLOATS * sizeof(float)),
                 vertices, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, count);
}

static void Fullscreen(const Target *target) {
    glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
    glViewport(0, 0, target->width, target->height);
    glBindVertexArray(s_gl.empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

/* What the passes shared by every kind of scene need from its own. */
typedef struct Finish {
    const Hd2dAir *air;
    float centre_x;              /* picture column the shafts fan out from */
    bool dust_where_lit;
    /* How far the interface is moved from the game's place for it, picture
     * columns and rows: a balloon goes along with who speaks. */
    float face_dx, face_dy;
} Finish;

static void FocusPass(void) {
    Bind(0, s_gl.scene_back.texture);
    glGenerateMipmap(GL_TEXTURE_2D);
    glUseProgram(s_gl.focus.id);
    Set1i(&s_gl.focus, "u_source", 0);
    Set2f(&s_gl.focus, "u_texel", 1.0f / (float)s_gl.width,
          1.0f / (float)s_gl.height);
    Fullscreen(&s_gl.scene);
}

static Batches s_batches;

/* Battle: the room, what marks its floor, then the actors in focus. */
static void DrawRoom(const Lufia2Hd2dScene *scene,
                     const Lufia2Hd2dView *view, Finish *finish) {
    Stage stage;
    BuildStage(scene, view, &stage);
    BuildBatches(scene, &stage, &s_batches);

    const Hd2dLook *look = stage.look;
    const float per_row =
        (float)view->content_height / (float)scene->height;
    finish->air = look->air;
    finish->centre_x = stage.centre_x;

    /* Room: backdrop and floor, blur radius in alpha. */
    glDisable(GL_BLEND);
    glUseProgram(s_gl.background.id);
    SetRoom(&s_gl.background, scene, &stage, view);
    Bind(0, s_gl.texture[0]);
    Set1i(&s_gl.background, "u_background", 0);
    {
        const float whole = (scene->background_cover - 0.80f) / 0.15f;
        Set4f(&s_gl.background, "u_columns", (float)scene->background_x0,
              (float)scene->background_x1,
              scene->brightness * scene->brightness,
              whole < 0.0f ? 0.0f : whole > 1.0f ? 1.0f : whole);
    }
    Set4f(&s_gl.background, "u_focus", stage.focus_row, stage.focus_half,
          0.046f * per_row, 0.032f * per_row);
    Set4f(&s_gl.background, "u_light", stage.light_x, stage.light_z,
          stage.light_radius, 2.6f * per_row);
    Set4f(&s_gl.background, "u_look", look->relief, look->air->fog_amount,
          0.62f, 0.78f);
    Set3f(&s_gl.background, "u_fog", look->air->fog);
    Fullscreen(&s_gl.scene_back);

    /* A glossy floor mirrors who stands on it; that does not touch the
     * stored blur radius. */
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    Bind(0, s_gl.texture[1]);
    glUseProgram(s_gl.reflection.id);
    SetRoom(&s_gl.reflection, scene, &stage, view);
    Set1i(&s_gl.reflection, "u_actors", 0);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    DrawBatch(&s_gl.reflection, s_batches.reflections,
              s_batches.reflection_vertices);
    glDisable(GL_BLEND);

    FocusPass();

    /* The actors, in focus, on top. */
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                        GL_ONE_MINUS_SRC_ALPHA);
    Bind(0, s_gl.texture[1]);
    glUseProgram(s_gl.actor.id);
    SetRoom(&s_gl.actor, scene, &stage, view);
    Set1i(&s_gl.actor, "u_actors", 0);
    DrawBatch(&s_gl.actor, s_batches.actors, s_batches.actor_vertices);
    glDisable(GL_BLEND);
}

/* ---- world map ------------------------------------------------------ */

typedef struct WorldStage {
    float focus_x, focus_y;      /* plane point the camera turns about */
    float sine, cosine;          /* of its pitch above the ground */
    /* What the tilt takes from a picture is given back by how it stands, so
     * that it shows as tall as it was drawn: the height a leaning card gains
     * for each texel of ground it covers, and the height of an upright one
     * for each row of its picture. */
    float lean, upright;
    float stretch;               /* of the picture, down the screen */
    float distance, focal;
    float centre_x, focus_row;   /* where that point lands in the picture */
} WorldStage;

static uint64_t Mix(uint64_t hash, const void *data, size_t size) {
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < size; i++) {
        hash ^= bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static void PlaneTexture(GLuint *texture) {
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

enum {
    TERRAIN_FOREST = 0x20,
    TERRAIN_SEA = 0x30,
    TERRAIN_MOUNTAIN = 0x40,
    /* The one figure on the world map that is no thing standing on the
     * ground but an opening in it: the stairs down to a cave, four
     * characters in a square of the plane's sheet. Nothing in the game's
     * data tells it from a house, so it is named here. */
    STAIRS_FIRST = 198,
    STAIRS_BELOW = 16,
    /* The mossy mountain is drawn in the greens of the lawn, which would
     * leave holes in it, and stands in a forest that must not go up with
     * it. Its characters are used for nothing else. */
    MOSS_BLOCK = 160,
    FOREST_CHARACTER = 126,
    /* Rows a figure may be carried up by the rows below it. */
    WORLD_STACK = 2,
};

static bool Mossy(unsigned tile) {
    return tile == 32u || tile == 33u || tile == 48u || tile == 49u ||
           (tile >= 128u && tile < 132u) || (tile >= 144u && tile < 148u);
}

/* The game says what kind of terrain a block is, not which of its pixels
 * are the peak, the tree or the village and which the ground they stand on.
 * The colours tell, and need no table: a colour is ground if the open
 * classes of terrain -- land, sand, sea -- are drawn in it to any extent.
 * Whatever else a block is drawn in is a figure. */
static void FindGround(const Lufia2Hd2dPlane *plane,
                       uint8_t ground[LUFIA2_HD2D_PLANE_COLOURS]) {
    enum { CLASSES = 16 };
    static uint32_t tiles_of[CLASSES][256];
    memset(tiles_of, 0, sizeof tiles_of);
    for (unsigned y = 0; y < plane->tiles_high; y++) {
        const uint8_t *terrain =
            plane->terrain + (size_t)(y / 2u) * plane->terrain_wide;
        const uint8_t *tiles = plane->tiles + (size_t)y * plane->tiles_wide;
        for (unsigned x = 0; x < plane->tiles_wide; x++)
            tiles_of[terrain[x / 2u] >> 4][tiles[x]]++;
    }
    memset(ground, 0, LUFIA2_HD2D_PLANE_COLOURS);
    for (unsigned class = 0; class < CLASSES; class++) {
        if (class == TERRAIN_MOUNTAIN >> 4 || class == TERRAIN_FOREST >> 4)
            continue;
        uint64_t uses[LUFIA2_HD2D_PLANE_COLOURS] = {0};
        uint64_t total = 0;
        for (unsigned tile = 0; tile < 256u; tile++) {
            const uint32_t count = tiles_of[class][tile];
            if (!count)
                continue;
            const uint8_t *pixels = plane->chars + tile * 64u;
            for (unsigned i = 0; i < 64u; i++)
                uses[pixels[i]] += count;
            total += (uint64_t)count * 64u;
        }
        for (unsigned colour = 0; colour < LUFIA2_HD2D_PLANE_COLOURS;
             colour++)
            if (total && uses[colour] * 100u >= total)
                ground[colour] = 1;
    }
}

/* What the block upkeep reads of a tile: whether it holds any figure, and
 * which columns of its top and bottom rows are figure, and bright figure. */
typedef struct TileFacts {
    uint8_t figure;
    uint8_t flat;                /* drawn in the ground, not standing on it */
    uint8_t top, bottom, top_bright, bottom_bright;
} TileFacts;

static void FindTileFacts(const Lufia2Hd2dPlane *plane,
                          const uint8_t ground[LUFIA2_HD2D_PLANE_COLOURS],
                          TileFacts facts[256]) {
    enum { BRIGHT = 130 };
    bool bright[LUFIA2_HD2D_PLANE_COLOURS];
    for (unsigned i = 0; i < LUFIA2_HD2D_PLANE_COLOURS; i++) {
        const unsigned colour = plane->cgram[i];
        bright[i] = (299u * (colour & 0x1fu) + 587u * ((colour >> 5) & 0x1fu) +
                     114u * ((colour >> 10) & 0x1fu)) * 255u / 31000u >=
                    BRIGHT;
    }
    memset(facts, 0, 256u * sizeof facts[0]);
    for (unsigned tile = 0; tile < 256u; tile++) {
        const uint8_t *pixels = plane->chars + tile * 64u;
        TileFacts *fact = &facts[tile];
        if (tile == STAIRS_FIRST || tile == STAIRS_FIRST + 1u ||
            tile == STAIRS_FIRST + STAIRS_BELOW ||
            tile == STAIRS_FIRST + STAIRS_BELOW + 1u) {
            fact->flat = 1;
            continue;
        }
        for (unsigned i = 0; i < 64u; i++)
            fact->figure |= !ground[pixels[i]];
        for (unsigned x = 0; x < 8u; x++) {
            const uint8_t top = pixels[x], bottom = pixels[56u + x];
            fact->top |= (uint8_t)(!ground[top] << x);
            fact->bottom |= (uint8_t)(!ground[bottom] << x);
            fact->top_bright |= (uint8_t)((!ground[top] && bright[top]) << x);
            fact->bottom_bright |=
                (uint8_t)((!ground[bottom] && bright[bottom]) << x);
        }
    }
}

static unsigned Bits(unsigned value) {
    unsigned count = 0;
    for (; value; value &= value - 1u)
        count++;
    return count;
}

/* One texel per block for the bake and the ray walk. Red: nothing stands
 * (0), an opening in the ground (32), figures stand (128), the mossy
 * mountain does (160), or figures stand and are mountains (255). Blue: how many
 * rows below carry this one, in 64ths of 255. Alpha: the block holds a
 * figure (255) or lies beside one that does (128), which is as far as
 * shadows are thrown. Green: zero where no figure stands within reach, which
 * is as far as a ray can come under a crest before it lands; else a third of
 * the rows the tallest crest in the block is up, its own or one a neighbour
 * lends it. Returns the tallest stack of rows. */
static unsigned UploadBlocks(const Lufia2Hd2dPlane *plane,
                             const TileFacts facts[256]) {
    enum { REACH = 3 };
    const unsigned wide = plane->terrain_wide, high = plane->terrain_high;
    const size_t blocks = (size_t)wide * high;
    uint8_t *texels = (uint8_t *)calloc(blocks, 4);
    uint8_t *figure = (uint8_t *)calloc(blocks, 2);
    if (!texels || !figure) {
        free(texels);
        free(figure);
        return 0;
    }
    uint8_t *row_near = figure + blocks;
    const uint8_t *terrain = plane->terrain;
#define AT(x, y) ((size_t)(((y) + high) % high) * wide + ((x) + wide) % wide)

    for (unsigned y = 0; y < high; y++)
        for (unsigned x = 0; x < wide; x++) {
            const uint8_t class = terrain[AT(x, y)];
            uint8_t stands = class == TERRAIN_MOUNTAIN ? 255u
                             : class == TERRAIN_SEA ? 0u : 128u;
            /* Land with the sea on both sides of it is a bridge. */
            if (stands == 128u && class != TERRAIN_FOREST &&
                ((terrain[AT(x - 1, y)] == TERRAIN_SEA &&
                  terrain[AT(x + 1, y)] == TERRAIN_SEA) ||
                 (terrain[AT(x, y - 1)] == TERRAIN_SEA &&
                  terrain[AT(x, y + 1)] == TERRAIN_SEA)))
                stands = 0;
            const uint8_t *tiles =
                plane->tiles + (size_t)(y * 2u) * plane->tiles_wide + x * 2u;
            /* An opening in the ground lies flat, and stays in sight: it
             * is where the party goes in. */
            if (facts[tiles[0]].flat || facts[tiles[1]].flat ||
                facts[tiles[plane->tiles_wide]].flat ||
                facts[tiles[plane->tiles_wide + 1u]].flat)
                stands = 32u;
            if (Mossy(tiles[plane->tiles_wide]))
                stands = MOSS_BLOCK;
            texels[AT(x, y) * 4u] = stands;
            figure[AT(x, y)] =
                stands >= 128u &&
                (facts[tiles[0]].figure || facts[tiles[1]].figure ||
                           facts[tiles[plane->tiles_wide]].figure ||
                           facts[tiles[plane->tiles_wide + 1u]].figure);
        }

    /* A figure taller than a block goes on in the block to the north: a
     * tower, a castle, a great snow peak. Then that block's card does not
     * start again at the ground but carries on from the crest below. Rows of
     * peaks are each their own, though rock meets rock between them, so
     * mountains go on only where the bright of a snowfield does. Forest is
     * rows of trees. */
    unsigned tallest = 0;
    for (unsigned pass = 0; pass < WORLD_STACK; pass++)
        for (unsigned y = 0; y < high; y++)
            for (unsigned x = 0; x < wide; x++) {
                const size_t here = AT(x, y), below = AT(x, y + 1);
                const uint8_t class = terrain[here];
                if (!figure[here] || !figure[below] ||
                    texels[below * 4u + 2u] != pass * 64u)
                    continue;
                if (texels[here * 4u] == MOSS_BLOCK &&
                    texels[below * 4u] == MOSS_BLOCK) {
                    texels[here * 4u + 2u] = (uint8_t)((pass + 1u) * 64u);
                    if (tallest < pass + 1u)
                        tallest = pass + 1u;
                    continue;
                }
                if (class != terrain[below] || class == TERRAIN_FOREST)
                    continue;
                const uint8_t *upper =
                    plane->tiles + (size_t)(y * 2u + 1u) * plane->tiles_wide +
                    x * 2u;
                const uint8_t *lower =
                    plane->tiles +
                    (size_t)((y * 2u + 2u) % plane->tiles_high) *
                        plane->tiles_wide + x * 2u;
                unsigned joined = 0;
                for (unsigned i = 0; i < 2u; i++) {
                    const TileFacts *above = &facts[upper[i]];
                    const TileFacts *under = &facts[lower[i]];
                    joined += class == TERRAIN_MOUNTAIN
                        ? Bits(above->bottom_bright & under->top_bright)
                        : Bits(above->bottom & under->top);
                }
                if (joined >= 3u) {
                    texels[here * 4u + 2u] = (uint8_t)((pass + 1u) * 64u);
                    tallest = pass + 1u;
                }
            }

    for (unsigned y = 0; y < high; y++)
        for (unsigned x = 0; x < wide; x++) {
            uint8_t near = 0;
            for (int d = -REACH; d <= REACH; d++)
                near |= figure[AT((int)x + d, y)];
            row_near[AT(x, y)] = near;
        }
    for (unsigned y = 0; y < high; y++)
        for (unsigned x = 0; x < wide; x++) {
            uint8_t near = 0;
            for (int d = -REACH; d <= REACH; d++)
                near |= row_near[AT(x, (int)y + d)];
            unsigned rows = texels[AT(x, y) * 4u + 2u];
            for (int dx = -1; dx <= 1; dx += 2)
                if (texels[AT((int)x + dx, y) * 4u + 2u] > rows)
                    rows = texels[AT((int)x + dx, y) * 4u + 2u];
            texels[AT(x, y) * 4u + 1u] =
                near ? (uint8_t)(85u * (1u + rows / 64u)) : 0u;
            uint8_t beside = 0;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++)
                    beside |= figure[AT((int)x + dx, (int)y + dy)];
            texels[AT(x, y) * 4u + 3u] =
                figure[AT(x, y)] ? 255u : beside ? 128u : 0u;
        }
#undef AT
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)wide, (GLsizei)high, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, texels);
    free(figure);
    free(texels);
    return tallest;
}

/* Keeps the plane's colour picture current. The game animates the sea by
 * rewriting characters and palette, so it is redrawn whenever any of its
 * inputs changes, and not otherwise. It is drawn at full brightness: a fade
 * would otherwise redraw it every frame. */
static bool EnsurePlane(const Lufia2Hd2dPlane *plane) {
    enum { MAX_ANISOTROPY = 0x84fe };
    const size_t cells = (size_t)plane->tiles_wide * plane->tiles_high;
    const int width = (int)plane->tiles_wide * 8;
    const int height = (int)plane->tiles_high * 8;
    /* Terrain is of use only where it lines up with the tiles, two a block,
     * on a plane the shaders can wrap by masking. */
    const bool relief =
        plane->terrain && plane->terrain_wide * 2u == plane->tiles_wide &&
        plane->terrain_high * 2u == plane->tiles_high &&
        !(plane->tiles_wide & (plane->tiles_wide - 1u)) &&
        !(plane->tiles_high & (plane->tiles_high - 1u));
    const size_t blocks =
        relief ? (size_t)plane->terrain_wide * plane->terrain_high : 0u;
    uint64_t signature = UINT64_C(1469598103934665603) ^ cells;
    signature = Mix(signature, plane->tiles, cells);
    signature = Mix(signature, plane->chars, LUFIA2_HD2D_PLANE_CHAR_BYTES);
    signature = Mix(signature, plane->cgram, sizeof plane->cgram);
    signature = Mix(signature, plane->terrain, blocks);
    const bool resized = s_gl.plane_wide != plane->tiles_wide ||
                         s_gl.plane_high != plane->tiles_high;
    s_gl.plane_relief = relief;
    if (!resized && signature == s_gl.plane_signature)
        return true;

    if (!s_gl.plane_tiles) {
        PlaneTexture(&s_gl.plane_tiles);
        PlaneTexture(&s_gl.plane_chars);
        PlaneTexture(&s_gl.plane_palette);
        PlaneTexture(&s_gl.plane_terrain);
        s_gl.blocks_signature = 0;
    }
    if (resized) {
        s_gl.plane_wide = s_gl.plane_high = 0;
        if (!CreateTarget(&s_gl.plane, width, height, GL_RGBA8,
                          GL_UNSIGNED_BYTE, true))
            return false;
        /* The world is a torus, and seen at a grazing angle. Anisotropy is
         * an extension; a driver without it just says no. */
        glBindTexture(GL_TEXTURE_2D, s_gl.plane.texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexParameterf(GL_TEXTURE_2D, MAX_ANISOTROPY, 8.0f);
        while (glGetError() != GL_NO_ERROR) {
        }
    }

    uint8_t ground[LUFIA2_HD2D_PLANE_COLOURS];
    uint8_t palette[LUFIA2_HD2D_PLANE_COLOURS][4];
    uint8_t trees[LUFIA2_HD2D_PLANE_COLOURS] = {0};
    if (relief) {
        FindGround(plane, ground);
        for (unsigned i = 0; i < 64u; i++)
            trees[plane->chars[FOREST_CHARACTER * 64u + i]] = 1;
    }
    for (unsigned i = 0; i < LUFIA2_HD2D_PLANE_COLOURS; i++) {
        const unsigned colour = plane->cgram[i];
        palette[i][0] = (uint8_t)((colour & 0x1fu) * 255u / 31u);
        palette[i][1] = (uint8_t)(((colour >> 5) & 0x1fu) * 255u / 31u);
        palette[i][2] = (uint8_t)(((colour >> 10) & 0x1fu) * 255u / 31u);
        palette[i][3] = !relief || ground[i] ? 0u : trees[i] ? 128u : 255u;
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    Bind(0, s_gl.plane_tiles);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)plane->tiles_wide,
                 (GLsizei)plane->tiles_high, 0, GL_RED, GL_UNSIGNED_BYTE,
                 plane->tiles);
    Bind(1, s_gl.plane_chars);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 128, 128, 0, GL_RED,
                 GL_UNSIGNED_BYTE, plane->chars);
    Bind(2, s_gl.plane_palette);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, LUFIA2_HD2D_PLANE_COLOURS, 1, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, palette);
    /* The sea's animation changes nothing the blocks are made from. */
    TileFacts facts[256];
    uint64_t blocks_signature = UINT64_C(1469598103934665603) ^ blocks;
    if (relief) {
        FindTileFacts(plane, ground, facts);
        blocks_signature = Mix(blocks_signature, facts, sizeof facts);
        blocks_signature = Mix(blocks_signature, plane->tiles, cells);
        blocks_signature = Mix(blocks_signature, plane->terrain, blocks);
    }
    Bind(3, s_gl.plane_terrain);
    if (blocks_signature != s_gl.blocks_signature) {
        s_gl.plane_stack = 0;
        if (relief) {
            s_gl.plane_stack = UploadBlocks(plane, facts);
        } else {
            static const uint8_t kNone[4] = {0, 0, 0, 0};
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, kNone);
        }
        s_gl.blocks_signature = blocks_signature;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    glDisable(GL_BLEND);
    glUseProgram(s_gl.plane_bake.id);
    Set1i(&s_gl.plane_bake, "u_tiles", 0);
    Set1i(&s_gl.plane_bake, "u_chars", 1);
    Set1i(&s_gl.plane_bake, "u_palette", 2);
    Set1i(&s_gl.plane_bake, "u_terrain", 3);
    Fullscreen(&s_gl.plane);
    Bind(0, s_gl.plane.texture);
    glGenerateMipmap(GL_TEXTURE_2D);

    s_gl.plane_wide = plane->tiles_wide;
    s_gl.plane_high = plane->tiles_high;
    s_gl.plane_signature = signature;
    return true;
}

static void BuildWorldStage(const Lufia2Hd2dScene *scene,
                            WorldStage *stage) {
    /* One plane pixel is one picture pixel where the party stands, as it is
     * in the game's view, so sprites keep their size. The map is in this
     * view from its first frame; nothing eases into it. */
    stage->sine = sinf(kWorldPitch);
    stage->cosine = cosf(kWorldPitch);
    stage->lean = (1.0f - stage->sine) / stage->cosine;
    stage->upright = 1.0f / stage->cosine;
    stage->stretch = 1.0f;
    stage->focal = kWorldFocal;
    stage->distance = kWorldFocal;
    stage->centre_x = (float)scene->native_x + 128.0f;
    stage->focus_row = kWorldFocusRow;
    stage->focus_x = scene->plane.origin_x + 128.0f;
    stage->focus_y = scene->plane.origin_y + kWorldPartyRow;
}

static void BuildWorldBatches(const Lufia2Hd2dScene *scene,
                              const WorldStage *stage, float origin_x,
                              float origin_y, Batches *batches) {
    const Lufia2Hd2dActor *order[LUFIA2_HD2D_MAX_ACTORS];
    for (unsigned i = 0; i < scene->actor_count; i++)
        order[i] = &scene->actor[i];
    /* North to south: nearer billboards paint over farther ones. */
    qsort(order, scene->actor_count, sizeof order[0], ByDepth);

    /* The picture shows the plane one to one, so a picture column is a
     * plane column and a row above the feet is a height above the ground. */
    const float east = origin_x - (float)scene->native_x;
    float *billboard = batches->actors;

    for (unsigned i = 0; i < scene->actor_count; i++) {
        const Lufia2Hd2dActor *actor = order[i];
        const float x0 = (float)actor->x0, x1 = (float)actor->x1;
        const float y0 = (float)actor->y0, y1 = (float)actor->y1;
        const float foot = (float)actor->foot;
        const float south = origin_y + foot;
        const bool floater = actor->kind == LUFIA2_HD2D_ACTOR_FLOATER;

        {
            const float columns[2] = {x0 - 1.0f, x1 + 1.0f};
            const float rows[2] = {y0 - 1.0f, y1 + 1.0f};
            float corner[4][3], a[4][4];
            for (int c = 0; c < 4; c++) {
                const float column = columns[c & 1], row = rows[c >> 1];
                corner[c][0] = east + column;
                corner[c][1] = (foot - row) * stage->upright;
                corner[c][2] = south;
                a[c][0] = column;
                a[c][1] = row;
                a[c][2] = floater ? 1.0f : 0.0f;
                a[c][3] = 1.0f;
            }
            const float clip[4] = {x0 - 0.5f, y0 - 0.5f, x1 + 0.5f,
                                   y1 + 0.5f};
            billboard = PutQuad(billboard, corner, a, clip);
        }
    }
    batches->reflection_vertices = 0;
    batches->actor_vertices =
        (int)((billboard - batches->actors) / QUAD_FLOATS);
}

static void SetWorld(const Program *program, const Lufia2Hd2dScene *scene,
                     const WorldStage *stage, const Lufia2Hd2dView *view) {
    Set4f(program, "u_pic", (float)scene->width, (float)scene->height,
          1.0f / (float)scene->width, 1.0f / (float)scene->height);
    Set4f(program, "u_eye", stage->focus_x, stage->focus_y, stage->distance,
          stage->focal);
    Set4f(program, "u_tilt", stage->sine, stage->cosine, stage->centre_x,
          stage->focus_row);
    Set1f(program, "u_stretch", stage->stretch);
    Set4f(program, "u_pp", 0.0f, 0.0f, 0.0f, (float)view->time);
    SetCast(program, scene);
    SetNdc(program, scene, view);
    /* The plane and what stands on it. */
    Bind(1, s_gl.plane.texture);
    Bind(2, s_gl.plane_terrain);
    Set1i(program, "u_plane", 1);
    Set1i(program, "u_terrain", 2);
    Set4f(program, "u_extent", (float)s_gl.plane.width,
          (float)s_gl.plane.height, 1.0f / (float)s_gl.plane.width,
          1.0f / (float)s_gl.plane.height);
    Set4f(program, "u_rise", stage->lean,
          stage->lean * 16.0f * (float)(1u + s_gl.plane_stack),
          s_gl.plane_relief ? 1.0f : 0.0f, 0.0f);
}

/* World map: the ground, what marks it, then the actors in focus. */
static bool DrawWorld(const Lufia2Hd2dScene *scene,
                      const Lufia2Hd2dView *view, Finish *finish) {
    WorldStage stage;
    if (!scene->plane.tiles || !scene->plane.chars ||
        !EnsurePlane(&scene->plane))
        return false;
    BuildWorldStage(scene, &stage);
    BuildWorldBatches(scene, &stage, scene->plane.origin_x,
                      scene->plane.origin_y, &s_batches);

    const float per_row =
        (float)view->content_height / (float)scene->height;
    const float lit = scene->brightness * scene->brightness;
    finish->air = &kAirWorld;
    finish->centre_x = stage.centre_x;

    glDisable(GL_BLEND);
    glUseProgram(s_gl.ground.id);
    SetWorld(&s_gl.ground, scene, &stage, view);
    Set4f(&s_gl.ground, "u_focus", 1.2f * per_row, 4.0f * per_row,
          2.2f * per_row, lit);
    Set4f(&s_gl.ground, "u_haze", kAirWorld.fog[0], kAirWorld.fog[1],
          kAirWorld.fog[2], kAirWorld.fog_amount);
    Fullscreen(&s_gl.scene_back);

    FocusPass();

    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                        GL_ONE_MINUS_SRC_ALPHA);
    Bind(0, s_gl.texture[1]);
    glUseProgram(s_gl.world_actor.id);
    SetWorld(&s_gl.world_actor, scene, &stage, view);
    Set1i(&s_gl.world_actor, "u_actors", 0);
    DrawBatch(&s_gl.world_actor, s_batches.actors, s_batches.actor_vertices);
    glDisable(GL_BLEND);
    return true;
}

/* ---- field ---------------------------------------------------------- */

static void FieldTexture(GLuint *texture, GLint filter) {
    glGenTextures(1, texture);
    glBindTexture(GL_TEXTURE_2D, *texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

static void UploadGround(const Lufia2Hd2dGround *ground) {
    const GLsizei wide = (GLsizei)ground->tiles_wide;
    const GLsizei high = (GLsizei)ground->tiles_high;
    if (!s_gl.field_lower) {
        FieldTexture(&s_gl.field_lower, GL_LINEAR);
        FieldTexture(&s_gl.field_upper, GL_LINEAR);
        FieldTexture(&s_gl.field_relief, GL_NEAREST);
    }
    const bool resized = s_gl.field_wide != ground->tiles_wide ||
                         s_gl.field_high != ground->tiles_high;
    const struct { GLuint texture; const uint8_t *pixels; GLsizei scale; }
        planes[3] = {
            {s_gl.field_lower, ground->lower, 8},
            {s_gl.field_upper, ground->upper, 8},
            {s_gl.field_relief, ground->relief, 8},
        };
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    for (int i = 0; i < 3; i++) {
        glBindTexture(GL_TEXTURE_2D, planes[i].texture);
        if (resized)
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, wide * planes[i].scale,
                         high * planes[i].scale, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, planes[i].pixels);
        else
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, wide * planes[i].scale,
                            high * planes[i].scale, GL_RGBA,
                            GL_UNSIGNED_BYTE, planes[i].pixels);
    }

    s_gl.field_wide = ground->tiles_wide;
    s_gl.field_high = ground->tiles_high;
}

static void SetField(const Program *program, const Lufia2Hd2dScene *scene,
                     const Lufia2Hd2dView *view) {
    const Lufia2Hd2dGround *ground = &scene->ground;
    Set4f(program, "u_pic", (float)scene->width, (float)scene->height,
          1.0f / (float)scene->width, 1.0f / (float)scene->height);
    Set4f(program, "u_pp", 0.0f, 0.0f, 0.0f, (float)view->time);
    SetCast(program, scene);
    SetNdc(program, scene, view);
    Bind(1, s_gl.field_lower);
    Bind(2, s_gl.field_upper);
    Bind(3, s_gl.field_relief);
    Set1i(program, "u_lower", 1);
    Set1i(program, "u_upper", 2);
    Set1i(program, "u_relief", 3);
    Set4f(program, "u_window", (float)ground->origin_x,
          (float)ground->origin_y, (float)ground->tiles_wide * 8.0f,
          (float)ground->tiles_high * 8.0f);
    Set4f(program, "u_rise", 0.0f, (float)ground->tallest, 0.0f,
          ground->tallest ? 1.0f : 0.0f);
}

/* The shape of what stands on a staged field (lufia2_hd2d_objects.h), all
 * in pixels: the foot line's window row, the height of the object's eaves,
 * how far past them its roof stays level, and the height of the wall in
 * this column. */
typedef struct StageShape {
    float foot, eave, flat, cap;
} StageShape;

/* Where a window pixel row of a tile is: its height above the ground and
 * the window row of the ground under it. Up to the top of the wall a row of
 * picture is a row of height. Above it is roof: level at the wall's height,
 * and once the picture is past the object's northernmost eaves rising, a
 * row of picture being partly height and partly a step north. */
static void StagePoint(const StageShape *shape, float row, float *height,
                       float *north) {
    const float above = shape->foot - row;
    const float past = above - shape->eave - shape->flat;
    float roof = shape->cap;
    if (past > 0.0f && shape->eave + kStagePitch * past > roof)
        roof = shape->eave + kStagePitch * past;
    *height = above < roof ? above : roof;
    *north = row + *height;
}

/* The height of what a card's foot line rests on: the ground, a floor that
 * lies lower, or the surface of the object it stands on, where that object
 * is at the card's foot line. Such an object's wall may be higher at one
 * edge of the tile than at the other; the lower counts, so that what stands
 * on it stands level. */
static float CardBase(const Lufia2Hd2dCard *card) {
    float base = -(float)card->sunk * 8.0f;
    if (card->on_rise && !card->lies) {
        const bool roofed = card->on_eave != 255u;
        float lowest = 1.0e6f;
        for (int edge = 0; edge < 2; edge++) {
            const StageShape host = {
                (float)card->foot + (float)card->on_rise * 8.0f,
                roofed ? (float)card->on_eave * 8.0f : 1.0e6f,
                (float)card->on_flat * 8.0f,
                roofed ? (float)card->on_cap[edge] : 1.0e6f};
            float height, north;
            StagePoint(&host, (float)card->foot, &height, &north);
            if (height < lowest)
                lowest = height;
        }
        base += lowest;
    }
    return base;
}

/* Where a window pixel row of a card is, at its left or its right edge. */
static void CardPoint(const Lufia2Hd2dCard *card, float base, int edge,
                      float row, float *height, float *north) {
    if (card->lies) {
        *height = base;
        *north = row + base;
        return;
    }
    const bool roofed = card->eave != 255u;
    const StageShape shape = {
        (float)card->foot, roofed ? (float)card->eave * 8.0f : 1.0e6f,
        (float)card->flat * 8.0f,
        roofed ? (float)card->cap[edge] : 1.0e6f};
    StagePoint(&shape, row, height, north);
    *height += base;
    *north += base;
}

/* The same row on the surface of the object the card stands on. */
static void HostPoint(const Lufia2Hd2dCard *card, int edge, float row,
                      float *height, float *north) {
    const bool roofed = card->on_eave != 255u;
    const StageShape host = {
        (float)card->foot + (float)card->on_rise * 8.0f,
        roofed ? (float)card->on_eave * 8.0f : 1.0e6f,
        (float)card->on_flat * 8.0f,
        roofed ? (float)card->on_cap[edge] : 1.0e6f};
    StagePoint(&host, row, height, north);
    *height -= (float)card->sunk * 8.0f;
    *north -= (float)card->sunk * 8.0f;
}

/* How many tiles the picture of a floor is carried on past its south end.
 * Seen from infinitely far the bank hides the floor at its foot exactly;
 * the camera stands nearer and sees a little of it under the bank. */
static int FloorReach(const Lufia2Hd2dCard *card) {
    return card->sunk > 5u ? 2 : 1;
}

/* What was never drawn and is filled in beside a card.
 *
 * Over a floor that lies lower the ground is open, and of that pit the maps
 * picture the north wall only: the walls at its west and its east are seen
 * edge on. They hang from the rim of the opening, beside the picture of the
 * floor and beside that of what stands down on it alike, and they are made
 * as the side of a building is, in the shade, showing on the side away from
 * the eye: of the north wall where one is drawn in this column, its courses
 * carried round the corner at their own height, and else of the edge of the
 * ground beside the pit. Past the floor's south end its last tile is
 * carried on under the bank.
 *
 * What stands down in a pit with the bank south of it, a post at the corner
 * of a bridge, ends at the bank only when seen from infinitely far: its
 * lowest row is drawn once more below it.
 *
 * What stands on a roof stands upright where the roof is drawn sloping away
 * behind it, so it is closed to a box: a cheek at either side from its edge
 * back to the roof, and a lid from its top edge. */
static float *PutCardSides(float *out, const Lufia2Hd2dCard *card,
                           const Lufia2Hd2dGround *ground, float centre_x) {
    const float x0 = (float)card->tx * 8.0f, x1 = x0 + 8.0f;
    const float y0 = (float)card->ty * 8.0f, y1 = y0 + 8.0f;
    const float origin_x = (float)ground->origin_x;
    const float origin_y = (float)ground->origin_y;
    const float layer = card->upper ? 1.0f : 0.0f;
    float corner[4][3], a[4][4];
    if (card->lies || !card->on_rise) {
        const float deep = (float)card->sunk * 8.0f;
        for (int east = 0; east < 2; east++) {
            if (!(card->edges & (east ? LUFIA2_HD2D_EDGE_EAST
                                      : LUFIA2_HD2D_EDGE_WEST)))
                continue;
            const int beside = (int)card->tx + (east ? 1 : -1);
            if (beside < 0 || beside >= (int)ground->tiles_wide)
                continue;
            const float edge = origin_x + (east ? x1 : x0);
            /* The west wall of a pit faces east, and is seen by an eye
             * east of it. */
            if (east ? edge <= centre_x : edge >= centre_x)
                continue;
            const float facing = east ? 1.0f : 3.0f;
            const bool faced = card->face_rows != 0;
            const float face_foot = (float)card->face_ty * 8.0f;
            /* The fragment runs three columns together, from this one into
             * the tile. */
            const float texel = faced ? (east ? x1 - 6.5f : x0 + 6.5f)
                                      : (east ? x1 + 0.5f : x0 - 0.5f);
            const float tile[4] = {
                faced ? x0 : (float)beside * 8.0f,
                faced ? face_foot - (float)card->face_rows * 8.0f : y0,
                faced ? x1 : (float)beside * 8.0f + 8.0f,
                faced ? face_foot : y1};
            for (int c = 0; c < 4; c++) {
                corner[c][0] = edge;
                corner[c][1] = c >> 1 ? -deep : 0.0f;
                corner[c][2] = origin_y + (c & 1 ? y1 : y0);
                a[c][0] = texel;
                a[c][1] = faced ? (c >> 1 ? face_foot : face_foot - deep)
                                : (c & 1 ? y1 : y0);
                a[c][2] = faced && card->face_upper ? 1.0f : 0.0f;
                a[c][3] = facing + (float)(c >> 1);
            }
            out = PutQuad(out, corner, a, tile);
        }
    }
    if (card->lies) {
        if (card->edges & LUFIA2_HD2D_EDGE_SOUTH) {
            const float deep = (float)card->sunk * 8.0f;
            const float tile[4] = {x0, y0, x1, y1};
            const int reach = FloorReach(card);
            for (int step = 1; step <= reach; step++) {
                for (int c = 0; c < 4; c++) {
                    corner[c][0] = origin_x + (c & 1 ? x1 : x0);
                    corner[c][1] = -deep;
                    corner[c][2] = origin_y + (c >> 1 ? y1 : y0) - deep +
                                   8.0f * (float)step;
                    a[c][0] = c & 1 ? x1 : x0;
                    a[c][1] = c >> 1 ? y1 : y0;
                    a[c][2] = layer;
                    a[c][3] = 0.0f;
                }
                out = PutQuad(out, corner, a, tile);
            }
        }
        return out;
    }
    const float base = CardBase(card);
    const float tile[4] = {x0, y0, x1, y1};
    if (card->sunk && !card->on_rise &&
        (card->edges & LUFIA2_HD2D_EDGE_SOUTH)) {
        float height, north;
        CardPoint(card, base, 0, y1, &height, &north);
        /* A quarter of its depth: more than the nearest camera sees. */
        const float down = height < 0.0f ? -0.25f * height : 0.0f;
        for (int c = 0; c < 4; c++) {
            corner[c][0] = origin_x + (c & 1 ? x1 : x0);
            corner[c][1] = c >> 1 ? height - down : height;
            corner[c][2] = origin_y + north;
            a[c][0] = c & 1 ? x1 : x0;
            a[c][1] = c >> 1 ? y0 + (down < 8.0f ? down : 8.0f) : y0;
            a[c][2] = layer;
            a[c][3] = 0.0f;
        }
        out = PutQuad(out, corner, a, tile);
    }
    if (!card->on_rise)
        return out;
    for (int east = 0; east < 2; east++) {
        if (!(card->edges & (east ? LUFIA2_HD2D_EDGE_EAST
                                  : LUFIA2_HD2D_EDGE_WEST)))
            continue;
        const float edge = origin_x + (east ? x1 : x0);
        if (east ? edge >= centre_x : edge <= centre_x)
            continue;
        const float texel = east ? x1 - 0.5f : x0 + 0.5f;
        const float facing = east ? 3.0f : 1.0f;
        for (int c = 0; c < 4; c++) {
            const float row = c >> 1 ? y1 : y0;
            float height, north;
            if (c & 1)
                HostPoint(card, east, row, &height, &north);
            else
                CardPoint(card, base, east, row, &height, &north);
            corner[c][0] = edge;
            corner[c][1] = height;
            corner[c][2] = origin_y + north;
            a[c][0] = texel;
            a[c][1] = row;
            a[c][2] = layer;
            a[c][3] = facing + (float)(c & 1);
        }
        out = PutQuad(out, corner, a, tile);
    }
    if (card->edges & LUFIA2_HD2D_EDGE_NORTH) {
        for (int c = 0; c < 4; c++) {
            const int east = c & 1;
            float height, north;
            if (c >> 1)
                CardPoint(card, base, east, y0, &height, &north);
            else
                HostPoint(card, east, y0, &height, &north);
            corner[c][0] = origin_x + (east ? x1 : x0);
            corner[c][1] = height;
            corner[c][2] = origin_y + north;
            a[c][0] = east ? x1 : x0;
            a[c][1] = y0 + 0.5f;
            a[c][2] = layer;
            a[c][3] = c >> 1 ? 5.0f : 6.0f;
        }
        out = PutQuad(out, corner, a, tile);
    }
    return out;
}

/* A staged field: the ground, what stands on it north to south, then the
 * sprites in focus, behind whatever of it the game draws over them. */
static bool DrawStage(const Lufia2Hd2dScene *scene,
                      const Lufia2Hd2dView *view, Finish *finish) {
    const Lufia2Hd2dGround *ground = &scene->ground;
    const GLsizei wide = (GLsizei)ground->tiles_wide * 8;
    const GLsizei high = (GLsizei)ground->tiles_high * 8;
    if (!s_gl.field_soil)
        FieldTexture(&s_gl.field_soil, GL_LINEAR);
    glBindTexture(GL_TEXTURE_2D, s_gl.field_soil);
    if (s_gl.soil_wide != ground->tiles_wide ||
        s_gl.soil_high != ground->tiles_high)
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, wide, high, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, ground->soil);
    else
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, wide, high, GL_RGBA,
                        GL_UNSIGNED_BYTE, ground->soil);
    s_gl.soil_wide = ground->tiles_wide;
    s_gl.soil_high = ground->tiles_high;

    {
        const char *tune = getenv("LUFIA2_HD2D_STAGE");
        if (tune)
            sscanf(tune, "%f,%f,%f", &kStageReach, &kStageLean,
                   &kStagePitch);
    }
    const float centre_x = (float)scene->native_x + 128.0f;
    const float lens[4] = {centre_x, kFieldPartyRow, 1.0f / kStageReach,
                           kStageLean};

    /* One quad a tile, already north to south; one a side, one a gable;
     * and what PutCardSides adds to a tile: at most two walls of a pit,
     * with the floor carried on or a lowest row drawn once more, or two
     * cheeks and a lid. */
    size_t filled = 0;
    for (unsigned i = 0; i < ground->card_count; i++) {
        const Lufia2Hd2dCard *card = &ground->cards[i];
        if (card->lies)
            filled += 2u + (size_t)FloorReach(card);
        else
            filled += 3u;
    }
    const size_t floats =
        ((size_t)ground->card_count + 2u * ground->side_count + filled) *
        QUAD_VERTICES * QUAD_FLOATS;
    if (floats > s_gl.card_room) {
        float *grown = (float *)realloc(s_gl.cards, floats * sizeof(float));
        if (!grown)
            return false;
        s_gl.cards = grown;
        s_gl.card_room = floats;
    }
    float *out = s_gl.cards;
    int hiding_from = -1, hiding_vertices = 0;
    for (int pass = 0; pass < 2; pass++) {
        /* What hides a sprite goes last, to be drawn again on its own. A
         * side hides none: a sprite can only stand in front of it. */
        if (pass == 1) {
            for (unsigned i = 0; i < ground->side_count; i++) {
                const Lufia2Hd2dSide *side = &ground->sides[i];
                const float x0 = (float)side->tx * 8.0f, x1 = x0 + 8.0f;
                const float y0 = (float)side->ty * 8.0f, y1 = y0 + 8.0f;
                const float edge = (float)ground->origin_x +
                                   (side->right ? x1 : x0);
                const float texel = side->right ? x1 - 0.5f : x0 + 0.5f;
                /* A wall that faces east is seen from the east only: the
                 * eye is over the centre column, and from the other side
                 * one would look at the inside of it over the ridge. */
                if (side->right ? edge >= centre_x : edge <= centre_x)
                    continue;
                const bool roofed = side->eave != 255u;
                const StageShape shape = {
                    (float)side->foot,
                    roofed ? (float)side->eave * 8.0f : 1.0e6f,
                    (float)side->flat * 8.0f,
                    roofed ? (float)side->cap : 1.0e6f};
                const float deep = shape.foot - (float)side->back;
                const float facing = side->right ? 3.0f : 1.0f;
                const float rows[2] = {y0, y1};
                const float tile[4] = {x0, y0, x1, y1};
                float corner[4][3], a[4][4];
                for (int c = 0; c < 4; c++) {
                    float height, north;
                    StagePoint(&shape, rows[c >> 1], &height, &north);
                    corner[c][0] = edge;
                    corner[c][1] = height;
                    corner[c][2] = (float)ground->origin_y + north -
                                   (c & 1 ? deep : 0.0f);
                    a[c][0] = texel;
                    a[c][1] = rows[c >> 1];
                    a[c][2] = side->upper ? 1.0f : 0.0f;
                    a[c][3] = facing + (float)(c & 1);
                }
                out = PutQuad(out, corner, a, tile);
                /* The gable: the triangle between the top of this wall and
                 * the roof above its edge, from where the roof starts to
                 * rise up to the ridge and down to the back, in the colours
                 * of the wall's top row. */
                const float roof = (float)side->gable * 8.0f;
                const float past = roof - shape.flat;
                const float ridge = shape.eave + kStagePitch * past;
                if (!side->gable || kStagePitch <= 0.0f ||
                    ridge <= shape.cap + 0.5f)
                    continue;
                const float from = shape.eave + shape.flat +
                                   (shape.cap - shape.eave) / kStagePitch;
                const float point[3][2] = {
                    {shape.cap, from - shape.cap},
                    {ridge, shape.eave + roof - ridge},
                    {shape.cap, deep}};
                static const int kCorner[4] = {0, 1, 0, 2};
                for (int c = 0; c < 4; c++) {
                    const int at = kCorner[c];
                    corner[c][0] = edge;
                    corner[c][1] = point[at][0];
                    corner[c][2] = (float)ground->origin_y + shape.foot -
                                   point[at][1];
                    a[c][0] = texel;
                    a[c][1] = y0 + 0.5f;
                    a[c][2] = side->upper ? 1.0f : 0.0f;
                    a[c][3] = facing + 0.5f * (float)at;
                }
                out = PutQuad(out, corner, a, tile);
            }
            for (unsigned i = 0; i < ground->card_count; i++)
                out = PutCardSides(out, &ground->cards[i], ground, centre_x);
            hiding_from = (int)((out - s_gl.cards) / QUAD_FLOATS);
        }
        for (unsigned i = 0; i < ground->card_count; i++) {
            const Lufia2Hd2dCard *card = &ground->cards[i];
            if ((card->high != 0) != (pass == 1))
                continue;
            const float x0 = (float)card->tx * 8.0f, x1 = x0 + 8.0f;
            const float y0 = (float)card->ty * 8.0f, y1 = y0 + 8.0f;
            const float columns[2] = {x0, x1}, rows[2] = {y0, y1};
            const bool roofed = card->eave != 255u && !card->lies;
            const float base = CardBase(card);
            float corner[4][3], a[4][4];
            for (int c = 0; c < 4; c++) {
                const float column = columns[c & 1], row = rows[c >> 1];
                /* The height of its eaves, for the shade under them. */
                const float eaves = (float)card->cap[c & 1] + base;
                float height, north;
                CardPoint(card, base, c & 1, row, &height, &north);
                corner[c][0] = (float)ground->origin_x + column;
                corner[c][1] = height;
                corner[c][2] = (float)ground->origin_y + north;
                a[c][0] = column;
                a[c][1] = row;
                a[c][2] = card->upper ? 1.0f : 0.0f;
                a[c][3] = roofed && eaves > 0.0f ? -(eaves + 1.0f) : 0.0f;
            }
            const float tile[4] = {x0, y0, x1, y1};
            out = PutQuad(out, corner, a, tile);
        }
    }
    const int card_vertices = (int)((out - s_gl.cards) / QUAD_FLOATS);
    hiding_vertices = card_vertices - hiding_from;

    const WorldStage stage = {.upright = 1.0f};
    BuildWorldBatches(scene, &stage, (float)scene->native_x, 0.0f,
                      &s_batches);

    const Hd2dAir *air = ground->enclosed ? &kAirRoom : &kAirTown;
    const float per_row =
        (float)view->content_height / (float)scene->height;
    const float lit = scene->brightness * scene->brightness;
    finish->air = air;
    finish->centre_x = centre_x;
    finish->dust_where_lit = ground->enclosed;

    const Program *const lit_programs[2] = {&s_gl.stage_ground,
                                            &s_gl.stage_card};
    for (int i = 0; i < 2; i++) {
        const Program *program = lit_programs[i];
        glUseProgram(program->id);
        SetField(program, scene, view);
        glUniform4fv(Uniform(program, "u_lens"), 1, lens);
        Set4f(program, "u_focus", 0.020f * per_row, 44.0f, 1.10f * per_row,
              lit);
        Set4f(program, "u_haze", air->fog[0], air->fog[1], air->fog[2],
              air->fog_amount);
        Set4f(program, "u_centre", centre_x, kFieldPartyRow,
              (float)ground->map_x, (float)ground->map_y);
        if (ground->enclosed)
            Set4f(program, "u_light", 1.0f, 0.34f, 0.92f, 120.0f);
        else
            Set4f(program, "u_light", 0.0f, 0.10f, 0.98f, 0.0f);
    }

    /* The ground, then what stands on it. A tile's picture is a rectangle
     * seen square on, so cutting it at its texels needs no blending. */
    glDisable(GL_BLEND);
    glUseProgram(s_gl.stage_ground.id);
    Bind(4, s_gl.field_soil);
    Set1i(&s_gl.stage_ground, "u_soil", 4);
    glUniform3f(Uniform(&s_gl.stage_ground, "u_backdrop"),
                (float)ground->backdrop[0] / 255.0f,
                (float)ground->backdrop[1] / 255.0f,
                (float)ground->backdrop[2] / 255.0f);
    /* The ground sets the depth for all that follows. */
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
    glDepthMask(GL_TRUE);
    Fullscreen(&s_gl.scene_back);
    /* Walls and roofs are no longer all one way up, so the order they are
     * drawn in is backed by a depth test; on one spot the upper layer comes
     * after the lower and wins. What is below the ground shows only where
     * the ground is open. */
    glDepthFunc(GL_LEQUAL);
    glUseProgram(s_gl.stage_card.id);
    Set1f(&s_gl.stage_card, "u_mask", 0.0f);
    DrawBatch(&s_gl.stage_card, s_gl.cards, card_vertices);
    glDisable(GL_DEPTH_TEST);

    FocusPass();

    /* The game's own rule decides where a sprite is hidden: where the map
     * draws a tile over it. Of what stands only those tiles are put in the
     * way, and a sprite in front of them is not behind them. */
    glBindFramebuffer(GL_FRAMEBUFFER, s_gl.scene.framebuffer);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glClearDepth(1.0);
    glClear(GL_DEPTH_BUFFER_BIT);
    if (hiding_vertices > 0) {
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glUseProgram(s_gl.stage_card.id);
        Set1f(&s_gl.stage_card, "u_mask", 1.0f);
        glBindVertexArray(s_gl.quad_vao);
        glDrawArrays(GL_TRIANGLES, hiding_from, hiding_vertices);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    }
    glDepthMask(GL_FALSE);

    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                        GL_ONE_MINUS_SRC_ALPHA);
    Bind(0, s_gl.texture[1]);
    glUseProgram(s_gl.stage_actor.id);
    SetField(&s_gl.stage_actor, scene, view);
    glUniform4fv(Uniform(&s_gl.stage_actor, "u_lens"), 1, lens);
    Set1f(&s_gl.stage_actor, "u_behind", kStageBehind);
    Set1i(&s_gl.stage_actor, "u_actors", 0);
    DrawBatch(&s_gl.stage_actor, s_batches.actors, s_batches.actor_vertices);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    return true;
}

/* ---- a town in real 3D --------------------------------------------- */

/* The camera hangs south of the party and looks down on it at this angle,
 * through a lens this wide (vertically, degrees); where the party stands a
 * map pixel across is as wide as in the game's picture. */
static const float kTownPi = 3.14159265f;
static float kTownPitch = 40.0f;
static float kTownFov = 30.0f;
static float kTownZoom = 1.0f;
/* Where the sun stands: degrees from north towards east, and above the
 * horizon. South-west, in front of the town and to the left, where the
 * shadows drawn into the maps say it is: they lie to the right of a crate
 * or a house and run back from it. */
static float kTownSunAzimuth = 225.0f;
static float kTownSunHeight = 45.0f;
/* Sprites stand this much taller than they are drawn. */
static float kTownUpright = 1.0f;
/* The party's feet below the game's position of it (the top left of its
 * cell), in map rows. */
static const float kTownPartyFeet = 15.0f;
/* The hole in a wall or the black that hides the party, in map pixels: all
 * open within the first, closed beyond the second. */
static const float kTownHoleSharp = 26.0f;
static const float kTownHoleFaded = 48.0f;
/* How much nearer the eye a room's front rim is drawn, in map pixels at
 * the party (user, 2026-12-29: "ik wil nog steeds dat Maxim bij die
 * onderste zwarte 'muur' er onder zit ipv erboven"): a sprite on the rim's
 * row stands up to 8 px before it, and then the rim covers it there, as
 * the beam does in the game's picture. */
static const float kTownRimPull = 12.0f;
/* Inside a room: how much light there is all over, how much more falls
 * through a window, and how much a fire gives at the distance it reaches
 * (map pixels); the daylight's way in through the back walls, south and
 * down, a little to the east. On the scale of the sun's light, which is
 * about 1.04. LUFIA2_HD2D_ROOM_LIGHT=ambient,window,fire,reach,glow,
 * glow reach to try. Little light all over and none through the windows
 * since the key light below came (2026-12-28): the user liked the deep
 * shade of a trial at 0.30 ("die donkerdere schaduw ... is best tof"), then
 * a little less deep (0.40, 2026-12-29), and the window's patch of daylight
 * lay over the middle of the floor and filled the shade of the counter and
 * the party in again. */
static float kRoomAmbient = 0.40f;
static float kRoomWindow = 0.0f;
static float kRoomFire = 0.30f;
static float kRoomFireReach = 44.0f;
/* A cave (blocksets DANJ and JIND) is dark and chill; what warmth there is
 * comes from its fires, and from lava (user, 2027-01-01: "donker (maar niet
 * te donker) en kil. De fakkels ... zijn de plekken waar wel iets van warm
 * licht binnenkomt ... lava geeft ook een rode, warme gloed af").
 * LUFIA2_HD2D_CAVE_LIGHT=ambient,key,fire,reach,lava to try; 0 as the first
 * lights a cave as any room. */
static float kCaveAmbient = 0.315f;
static float kCaveKey = 0.42f;
static float kCaveFire = 1.25f;
static float kCaveFireReach = 58.0f;
static float kCaveLava = 0.95f;
static const uint8_t kCaves[] = {
    0x05, 0x06, 0x07, 0x0a, 0x0b, 0x0c, 0x18, 0x19, 0x1a, 0x27, 0x28, 0x29,
    0x2a, 0x40, 0x41, 0x42, 0x43, 0x44, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66,
    0x67, 0x7f, 0x80, 0x81, 0x82, 0x83, 0x84, 0xa4, 0xa5, 0xc1, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xef,                                   /* DANJ */
    0x11, 0x12, 0x13, 0x14, 0x1b, 0x47, 0x48, 0x49, 0x4a, 0x7c, 0x8c, 0x8d,
    0x8e, 0x8f, 0x90, 0xb3, 0xb4, 0xd2, 0xd3, 0xd4, 0xd5,           /* JIND */
};
/* How much a window glows into the room beside the patch of daylight, as
 * a share of that daylight, and how far (map pixels); a window this many
 * pixels of glass counts as a large one. */
static float kRoomWindowGlow = 0.5f;
/* A room's key light: high, from the front left, where the town's sun
 * stands, over the full height of the front wall the view cuts away. Its
 * shade lies where the maps draw their shadow tiles inside: a band along
 * the front wall and along the left wall, behind a counter, under a bench;
 * the furniture and the sprites throw theirs too.
 * LUFIA2_HD2D_ROOM_KEY=strength,azimuth,height to try. The shade a little
 * lighter since 2026-12-29 (user: "schaduwintensiteit mag toch weer iets
 * lager"): ambient 0.30 -> 0.40, key 0.80 -> 0.70, about as bright where
 * lit, the shade 0.36 of it instead of 0.27. */
static float kRoomKey = 0.70f;
static float kRoomKeyAzimuth = 225.0f;
static float kRoomKeyHeight = 60.0f;
/* Daylight through a room's doors (the builder's "door", scene chunk
 * DOR1). The key light fell in slanting through the gap (user, 2026-12-29:
 * "hoort de lichtinval bij de deur niet symmetrischer?"); it stops at the
 * door now (the builder's caster over the doorway), and the open door is a
 * light of its own (user: "de open deur is een lichtbron, dus hij zou de
 * schaduw in een cone moeten opbreken"): its doorway lit full, a cone into
 * the room widening this many degrees to each side and dying out over this
 * many pixels, up to the opening's height. As strong as the key light.
 * LUFIA2_HD2D_ROOM_DOOR=strength,spread,reach,height to try. */
static float kRoomDoor = 0.70f;
static float kRoomDoorSpread = 30.0f;
static float kRoomDoorReach = 56.0f;
static float kRoomDoorHeight = 28.0f;
static float kRoomWindowReach = 48.0f;
static const float kRoomLargeWindow = 256.0f;
static const float kRoomWindowDir[3] = {0.25f, -0.70f, 1.0f};

enum {
    TOWN_SHADOW_SIZE = 4096,
    TOWN_HEIGHT_SIZE = 2048,
    TOWN_CAST_SIZE = 2048,
    TOWN_FAR_VERTICES = 24,
    TOWN_FLOOD_VERTICES = 6,     /* a full channel: its picture */
};

typedef struct TownMat {
    float m[16];                 /* column-major */
} TownMat;

static TownMat TownMul(TownMat a, TownMat b) {
    TownMat r;
    for (int c = 0; c < 4; c++)
        for (int row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++)
                sum += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = sum;
        }
    return r;
}

static TownMat TownRows(const float r[16]) {
    TownMat m;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            m.m[j * 4 + i] = r[i * 4 + j];
    return m;
}

static void TownNorm(float v[3]) {
    const float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 0.0f)
        v[0] /= l, v[1] /= l, v[2] /= l;
}

static TownMat TownLookAt(const float eye[3], const float at[3]) {
    float f[3] = {at[0] - eye[0], at[1] - eye[1], at[2] - eye[2]};
    TownNorm(f);
    /* Up is +y; the eye never looks straight down. */
    float side[3] = {-f[2], 0.0f, f[0]};
    TownNorm(side);
    const float up[3] = {side[1] * f[2] - side[2] * f[1],
                         side[2] * f[0] - side[0] * f[2],
                         side[0] * f[1] - side[1] * f[0]};
    const float r[16] = {
        side[0], side[1], side[2],
        -(side[0] * eye[0] + side[1] * eye[1] + side[2] * eye[2]),
        up[0], up[1], up[2],
        -(up[0] * eye[0] + up[1] * eye[1] + up[2] * eye[2]),
        -f[0], -f[1], -f[2], f[0] * eye[0] + f[1] * eye[1] + f[2] * eye[2],
        0.0f, 0.0f, 0.0f, 1.0f};
    return TownRows(r);
}

static TownMat TownPerspective(float fovy, float aspect, float near_z,
                               float far_z) {
    const float t = 1.0f / tanf(fovy * 0.5f);
    const float r[16] = {
        t / aspect, 0.0f, 0.0f, 0.0f,
        0.0f, t, 0.0f, 0.0f,
        0.0f, 0.0f, (far_z + near_z) / (near_z - far_z),
        2.0f * far_z * near_z / (near_z - far_z),
        0.0f, 0.0f, -1.0f, 0.0f};
    return TownRows(r);
}

static TownMat TownBox(float l, float r, float b, float t, float n, float f) {
    const float m[16] = {
        2.0f / (r - l), 0.0f, 0.0f, -(r + l) / (r - l),
        0.0f, 2.0f / (t - b), 0.0f, -(t + b) / (t - b),
        0.0f, 0.0f, -2.0f / (f - n), -(f + n) / (f - n),
        0.0f, 0.0f, 0.0f, 1.0f};
    return TownRows(m);
}

/* Normalised device coordinates of a point. */
static void TownProject(const TownMat *m, const float p[3], float out[3]) {
    float v[4];
    for (int k = 0; k < 4; k++)
        v[k] = m->m[k] * p[0] + m->m[4 + k] * p[1] + m->m[8 + k] * p[2] +
               m->m[12 + k];
    const float w = fabsf(v[3]) > 1e-6f ? v[3] : 1e-6f;
    out[0] = v[0] / w;
    out[1] = v[1] / w;
    out[2] = v[2] / w;
}

/* Keeps a card upright on the screen. To a camera that looks down, upright
 * lines lean outward, more so further from the middle: a townsman near the
 * picture's edge leaned over by some twenty degrees, and turned over as the
 * view passed by. Each corner is moved along the card's own row, by as much
 * as its height would carry the card's middle sideways from over its feet:
 * the card looks as it does in the middle of the picture. It stays in its
 * plane, so depth, height and feet are as they were. */
static void TownKeepUpright(const TownMat *mvp, const float eye[3],
                            const float feet[3], float corner[4][3]) {
    const float *m = mvp->m;
    const float base = m[3] * feet[0] + m[7] * feet[1] + m[11] * feet[2] +
                       m[15];
    if (!(base > 1.0f))
        return;
    for (int c = 0; c < 4; c++) {
        const float far = m[3] * feet[0] + m[7] * corner[c][1] +
                          m[11] * corner[c][2] + m[15];
        corner[c][0] += (feet[0] - eye[0]) * (far / base - 1.0f);
    }
}

static void SetMat(const Program *p, const char *n, const TownMat *m) {
    glUniformMatrix4fv(Uniform(p, n), 1, GL_FALSE, m->m);
}

/* Points the hidden-cell test of `p` at the cells last uploaded, or turns
 * it off. The sampler is never left without a texture: until a room has
 * uploaded its cells, one cell, shown. */
static void SetHide(const Program *p, bool masked) {
    glActiveTexture(GL_TEXTURE8);
    if (!s_gl.town_hide) {
        static const uint8_t shown = 0;
        glGenTextures(1, &s_gl.town_hide);
        glBindTexture(GL_TEXTURE_2D, s_gl.town_hide);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1, 1, 0, GL_RED,
                     GL_UNSIGNED_BYTE, &shown);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    glBindTexture(GL_TEXTURE_2D, s_gl.town_hide);
    glActiveTexture(GL_TEXTURE0);
    Set1i(p, "u_hide", 8);
    Set3f(p, "u_hide_size", (const float[3]){(float)s_gl.town_hide_wide,
                                             (float)s_gl.town_hide_high,
                                             masked ? 1.0f : 0.0f});
}

/* A depth map of this size, one at hand if there is: making one takes the
 * system longer (it hands out tens of megabytes, cleared) than drawing it. */
static GLuint TakeDepth(int size, bool compare) {
    GLuint *spare = s_gl.town_spare[compare ? 1 : 0];
    for (int i = 0; i < 2; i++)
        if (spare[i]) {
            const GLuint texture = spare[i];
            spare[i] = 0;
            return texture;
        }
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, size, size, 0,
                 GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (compare) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE,
                        GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    }
    return texture;
}

static void GiveDepth(GLuint *texture, bool compare);

/* Two depth maps of each size at hand from the start, for the town drawn
 * and the one to come, cleared once: the system finds the memory for one
 * when it is first drawn in, which takes longer than a frame. Only where
 * there are towns to be shown. */
static void MakeDepths(void) {
    if (!Lufia2Hd2dTownWanted())
        return;
    GLuint framebuffer, made[4];
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    glClearDepth(1.0);
    glDepthMask(GL_TRUE);
    for (int i = 0; i < 4; i++) {
        made[i] = TakeDepth(i < 2 ? TOWN_SHADOW_SIZE : TOWN_HEIGHT_SIZE,
                            i < 2);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                               GL_TEXTURE_2D, made[i], 0);
        glClear(GL_DEPTH_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    for (int i = 0; i < 4; i++)
        GiveDepth(&made[i], i < 2);
}

static void GiveDepth(GLuint *texture, bool compare) {
    GLuint *spare = s_gl.town_spare[compare ? 1 : 0];
    if (!*texture)
        return;
    int at = 0;
    while (at < 2 && spare[at])
        at++;
    if (at < 2)
        spare[at] = *texture;
    else
        glDeleteTextures(1, texture);
    *texture = 0;
}

/* What of a square map of `size` seen through `mvp` the box holds: x, y,
 * wide, high in its pixels, with a margin; false for nothing. */
static bool TownScissor(const TownMat *mvp, const float box[6], int size,
                        GLint out[4]) {
    if (box[0] > box[3])
        return false;
    float lo[2] = {1e9f, 1e9f}, hi[2] = {-1e9f, -1e9f};
    for (int c = 0; c < 8; c++) {
        const float p[3] = {box[c & 1 ? 3 : 0], box[c & 2 ? 4 : 1],
                            box[c & 4 ? 5 : 2]};
        for (int k = 0; k < 2; k++) {
            const float value =
                (mvp->m[k] * p[0] + mvp->m[4 + k] * p[1] +
                 mvp->m[8 + k] * p[2] + mvp->m[12 + k]) * 0.5f + 0.5f;
            lo[k] = fminf(lo[k], value);
            hi[k] = fmaxf(hi[k], value);
        }
    }
    for (int k = 0; k < 2; k++) {
        int from = (int)floorf(fmaxf(lo[k], 0.0f) * (float)size) - 2;
        int to = (int)ceilf(fminf(hi[k], 1.0f) * (float)size) + 2;
        if (from < 0) from = 0;
        if (to > size) to = size;
        if (from >= to)
            return false;
        out[k] = from;
        out[2 + k] = to - from;
    }
    return true;
}

/* Water on its way up or down, in every channel at once. Only what one sees
 * of it: it throws no shadow. */
static void DrawMovingWater(const Lufia2Hd2dTown *town) {
    if (s_gl.town_water_moves)
        glDrawArrays(GL_TRIANGLES, (GLint)s_gl.town_flood_first,
                     (GLsizei)(town->flood_count * TOWN_FLOOD_VERTICES));
}

/* The channels that are full now, level with the floor. */
static void DrawFloods(const Lufia2Hd2dTown *town) {
    for (unsigned i = 0; i < town->flood_count; i++)
        if (s_gl.town_flooded >> i & 1u)
            glDrawArrays(GL_TRIANGLES,
                         (GLint)(s_gl.town_flood_first +
                                 i * TOWN_FLOOD_VERTICES),
                         TOWN_FLOOD_VERTICES);
}

/* Renders the town into the depth map `texture` (0: one is taken) seen
 * through `mvp`; `masked`, only the rooms shown; `casters`, with what only
 * throws shadow; `stale`, only the part of the map that holds that box. */
static GLuint TownDepthMap(const Lufia2Hd2dTown *town, const TownMat *mvp,
                           GLuint texture, int size, bool compare,
                           const float right[3], bool masked, bool casters,
                           const float *stale) {
    GLuint framebuffer;
    GLint part[4];
    if (!texture) {
        texture = TakeDepth(size, compare);
        stale = NULL;
    }
    if (stale && !TownScissor(mvp, stale, size, part))
        return texture;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D,
                           texture, 0);
    glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    glViewport(0, 0, size, size);
    if (stale) {
        glEnable(GL_SCISSOR_TEST);
        glScissor(part[0], part[1], part[2], part[3]);
    }
    glClearDepth(1.0);
    glDepthMask(GL_TRUE);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDisable(GL_CULL_FACE);     /* much of the town is one-sided */
    if (compare) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.5f, 2.0f);
    }
    glUseProgram(s_gl.town_depth.id);
    SetMat(&s_gl.town_depth, "u_mvp", mvp);
    glUniform3fv(Uniform(&s_gl.town_depth, "u_right"), 1, right);
    Set2f(&s_gl.town_depth, "u_texsize", (float)town->tex_w,
          (float)town->tex_h);
    Set1i(&s_gl.town_depth, "u_atlas", 5);
    SetHide(&s_gl.town_depth, masked);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D_ARRAY, s_gl.town_atlas);
    glBindVertexArray(s_gl.town_vao);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)town->surface_from);
    DrawFloods(town);
    if (casters && s_gl.town_cast_count)
        glDrawArrays(GL_TRIANGLES, (GLint)s_gl.town_cast_first,
                     (GLsizei)s_gl.town_cast_count);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_DEPTH_TEST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    glActiveTexture(GL_TEXTURE0);
    return texture;
}

/* No tile drawn anew since the depth maps were made. */
static void TownNoneStale(void) {
    for (int k = 0; k < 3; k++) {
        s_gl.town_stale[k] = 1e9f;
        s_gl.town_stale[3 + k] = -1e9f;
    }
}

/* A tile's pictures changed: the depth maps no longer hold where it shows. */
static void TownStale(const Lufia2Hd2dTown *town, size_t tile) {
    if (!town->tile_box) {
        s_gl.town_maps_hold = false;
        return;
    }
    const float *box = town->tile_box + tile * 6u;
    for (int k = 0; k < 3; k++) {
        s_gl.town_stale[k] = fminf(s_gl.town_stale[k], box[k]);
        s_gl.town_stale[3 + k] = fmaxf(s_gl.town_stale[3 + k], box[3 + k]);
    }
}

/* Frees what the town in s_gl's fields has. */
static void FreeTown(void) {
    if (s_gl.town_vbo) glDeleteBuffers(1, &s_gl.town_vbo);
    if (s_gl.town_vao) glDeleteVertexArrays(1, &s_gl.town_vao);
    if (s_gl.town_atlas) glDeleteTextures(1, &s_gl.town_atlas);
    GiveDepth(&s_gl.town_shadow, true);
    GiveDepth(&s_gl.town_key, true);
    GiveDepth(&s_gl.town_height, false);
    free(s_gl.town_shown);
    free(s_gl.town_asked);
    free(s_gl.town_touched);
    memset(&s_gl.town_now, 0, sizeof s_gl.town_now);
}

/* The town in s_gl's fields is drawn no more: its depth maps go to the
 * next, and what the game drew anew in it has to go back as built, as it
 * is when a scene comes up. */
static void LeaveTown(void) {
    GiveDepth(&s_gl.town_shadow, true);
    GiveDepth(&s_gl.town_key, true);
    GiveDepth(&s_gl.town_height, false);
    s_gl.town_sunny = s_gl.town_key_sun = s_gl.town_maps_hold = false;
    if (s_gl.town_stage > TOWN_RESTORE)
        s_gl.town_stage = TOWN_RESTORE;
}

/* Changes places between the town in s_gl's fields and one kept. */
static void SwapTown(TownObjects *kept) {
    const TownObjects now = s_gl.town_now;
    s_gl.town_now = *kept;
    *kept = now;
}

/* Where the town with this content is kept, or where it is to go: in the
 * place of the one longest unused. */
static TownObjects *KeptTown(uint32_t content) {
    TownObjects *room = &s_gl.town_kept[0];
    for (int i = 0; i < TOWN_KEPT; i++) {
        TownObjects *kept = &s_gl.town_kept[i];
        if (kept->town_content == content)
            return kept;
        if (!kept->town_content ||
            (room->town_content &&
             (int32_t)(kept->town_used - room->town_used) < 0))
            room = kept;
    }
    SwapTown(room);
    FreeTown();
    SwapTown(room);
    return room;
}

/* Lets go of every town there is. */
static void DropTown(void) {
    FreeTown();
    for (int i = 0; i < TOWN_KEPT; i++) {
        SwapTown(&s_gl.town_kept[i]);
        FreeTown();
    }
    s_gl.town_generation = 0;
    /* The rooms' cells stay uploaded; what was made for them goes. */
    s_gl.town_hide_generation = 0;
    s_gl.town_light_count = 0;
}

/* Releases what lasts beyond any one town. */
static void DropTownExtras(void) {
    if (s_gl.town_hide) glDeleteTextures(1, &s_gl.town_hide);
    if (s_gl.town_no_shadow) glDeleteTextures(1, &s_gl.town_no_shadow);
    s_gl.town_hide = s_gl.town_no_shadow = 0;
    s_gl.town_masked = false;
    if (s_gl.town_cast_fbo) glDeleteFramebuffers(1, &s_gl.town_cast_fbo);
    if (s_gl.town_cast_map) glDeleteTextures(1, &s_gl.town_cast_map);
    s_gl.town_cast_fbo = s_gl.town_cast_map = 0;
    for (int i = 0; i < 4; i++) {
        GLuint *spare = &s_gl.town_spare[i >> 1][i & 1];
        if (*spare) glDeleteTextures(1, spare);
        *spare = 0;
    }
}

/* The sun's fields (direction, its view over all of the town, a pixel and
 * the bias in it, the direction across) for a light at `azimuth` degrees
 * from north towards east, `height` above the horizon. */
static void TownLightFrom(const Lufia2Hd2dTown *town, float azimuth,
                          float height) {
    const float a = azimuth * kTownPi / 180.0f;
    const float e = height * kTownPi / 180.0f;
    float *sun = s_gl.town_sun;
    sun[0] = sinf(a) * cosf(e);
    sun[1] = sinf(e);
    sun[2] = -cosf(a) * cosf(e);
    const float *lo = town->lo, *hi = town->hi;
    const float mid[3] = {(lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f,
                          (lo[2] + hi[2]) * 0.5f};
    const float eye[3] = {mid[0] + sun[0] * 3000.0f,
                          mid[1] + sun[1] * 3000.0f,
                          mid[2] + sun[2] * 3000.0f};
    const TownMat view = TownLookAt(eye, mid);
    float bl[3] = {1e9f, 1e9f, 1e9f}, bh[3] = {-1e9f, -1e9f, -1e9f};
    for (int c = 0; c < 8; c++) {
        const float p[3] = {c & 1 ? hi[0] : lo[0], c & 2 ? hi[1] : lo[1],
                            c & 4 ? hi[2] : lo[2]};
        for (int k = 0; k < 3; k++) {
            const float value = view.m[k] * p[0] + view.m[4 + k] * p[1] +
                                view.m[8 + k] * p[2] + view.m[12 + k];
            if (value < bl[k]) bl[k] = value;
            if (value > bh[k]) bh[k] = value;
        }
    }
    const float half = fmaxf(bh[0] - bl[0], bh[1] - bl[1]) * 0.5f + 4.0f;
    const float cx = (bl[0] + bh[0]) * 0.5f, cy = (bl[1] + bh[1]) * 0.5f;
    const float n = -bh[2] - 4.0f, f = -bl[2] + 4.0f;
    const TownMat mvp = TownMul(
        TownBox(cx - half, cx + half, cy - half, cy + half, n, f), view);
    memcpy(s_gl.town_sun_mvp, mvp.m, sizeof mvp.m);
    s_gl.town_shadow_px[0] = 1.0f / (2.0f * half);
    s_gl.town_shadow_px[1] = 0.5f / (f - n);
    float *right = s_gl.town_right;
    right[0] = 1.0f, right[1] = 0.0f, right[2] = 0.0f;
    const float flat = sqrtf(sun[0] * sun[0] + sun[2] * sun[2]);
    if (flat > 1e-4f)
        right[0] = sun[2] / flat, right[2] = -sun[0] / flat;
}

/* The programs of a town. Linked with the others, before the first picture:
 * the driver may take most of a second over them the first time. */
static bool EnsureTownPrograms(void) {
    if (s_gl.town_failed)
        return false;
    if (s_gl.town.id)
        return true;
    if (!Link(&s_gl.town, kTownVertex, kTownFragment, "town") ||
        !Link(&s_gl.town_depth, kTownDepthVertex, kTownDepthFragment,
              "town depth") ||
        !Link(&s_gl.town_actor, kTownActorVertex, kTownActorFragment,
              "town actor") ||
        !Link(&s_gl.town_cast, kTownActorVertex, kTownCastFragment,
              "town cast") ||
        !Link(&s_gl.town_contact, kTownActorVertex, kTownContactFragment,
              "town contact")) {
        s_gl.town_failed = true;
        return false;
    }
    return true;
}

/* A town's buffer, made: its triangles are to come, and behind them go the
 * land beyond the map and what only throws shadow. */
static bool StartTown(const Lufia2Hd2dTown *town) {
    const size_t stride = LUFIA2_HD2D_TOWN_FLOATS;
    const size_t tail = TOWN_FAR_VERTICES +
                        (town->casters ? town->cast_count : 0u) +
                        (size_t)town->flood_count * TOWN_FLOOD_VERTICES;
    float *v = (float *)malloc(tail * stride * sizeof(float));
    if (!v)
        return false;
    {
        /* Land beyond the map, a little below its ground: a ring round the
         * map, which may itself lie lower in places (a canal). Where the
         * scene builds land past the map's edges (BND1), the ring starts
         * past that, so as not to cover a canal running on in it. */
        const float w0 = -16.0f * (float)town->band[0];
        const float mw = (float)town->tiles_wide * 8.0f +
                         16.0f * (float)town->band[1];
        const float z0 = -16.0f * (float)town->band[2];
        const float mh = (float)town->tiles_high * 8.0f +
                         16.0f * (float)town->band[3];
        const float far = 3000.0f;
        const float strips[4][4] = {
            {w0 - far, z0 - far, mw + far, z0},   /* north */
            {w0 - far, mh, mw + far, mh + far},   /* south */
            {w0 - far, z0, w0, mh},               /* west */
            {mw, z0, mw + far, mh},               /* east */
        };
        static const int kOrder[6] = {0, 1, 2, 0, 2, 3};
        float *out = v;
        for (int q = 0; q < 4; q++) {
            const float x0 = strips[q][0], z0 = strips[q][1];
            const float x1 = strips[q][2], z1 = strips[q][3];
            const float corner[4][2] = {{x0, z1}, {x1, z1}, {x1, z0},
                                        {x0, z0}};
            for (int i = 0; i < 6; i++, out += stride) {
                memset(out, 0, stride * sizeof(float));
                out[0] = corner[kOrder[i]][0];
                out[1] = -0.4f;
                out[2] = corner[kOrder[i]][1];
                out[7] = 1.0f;
                out[9] = 10.0f;
            }
        }
    }
    /* What only throws shadow, after the land beyond: no pass but the
     * room's key light draws it. */
    s_gl.town_cast_first = town->vertices + TOWN_FAR_VERTICES;
    s_gl.town_cast_count = town->casters ? town->cast_count : 0u;
    if (s_gl.town_cast_count)
        memcpy(v + (size_t)TOWN_FAR_VERTICES * stride, town->casters,
               (size_t)s_gl.town_cast_count * stride * sizeof(float));
    /* A channel full of water, level with the floor: the map's picture as
     * it lies there. */
    s_gl.town_flood_first = s_gl.town_cast_first + s_gl.town_cast_count;
    s_gl.town_flooded = 0;
    s_gl.town_water_moves = false;
    s_gl.town_water_y = 0.0f;
    for (unsigned i = 0; i < town->flood_count; i++) {
        const uint16_t *b = town->floods + (size_t)i * LUFIA2_HD2D_TOWN_FLOOD;
        static const int kOrder[6] = {0, 1, 2, 0, 2, 3};
        float *out = v + ((size_t)TOWN_FAR_VERTICES + s_gl.town_cast_count +
                          (size_t)i * TOWN_FLOOD_VERTICES) * stride;
        for (int k = 0; k < TOWN_FLOOD_VERTICES; k++, out += stride) {
            const int c = kOrder[k];
            memset(out, 0, stride * sizeof(float));
            out[0] = out[3] = 8.0f * (float)(c == 1 || c == 2 ? b[2] : b[0]);
            out[2] = out[4] = 8.0f * (float)(c < 2 ? b[3] : b[1]);
            out[5] = 4.0f;
            out[7] = 1.0f;
            out[9] = (float)(b[8] ? LUFIA2_HD2D_TOWN_WATER
                                  : LUFIA2_HD2D_TOWN_GROUND);
        }
    }
    glGenVertexArrays(1, &s_gl.town_vao);
    glBindVertexArray(s_gl.town_vao);
    glGenBuffers(1, &s_gl.town_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, s_gl.town_vbo);
    const size_t before = (size_t)town->vertices * stride * sizeof(float);
    const size_t behind = tail * stride * sizeof(float);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(before + behind), NULL,
                 GL_STATIC_DRAW);
    glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)before, (GLsizeiptr)behind, v);
    free(v);
    {
        const GLsizei bytes = (GLsizei)(stride * sizeof(float));
        const int sizes[5] = {3, 2, 1, 3, 1};
        size_t offset = 0;
        for (int i = 0; i < 5; i++) {
            glEnableVertexAttribArray((GLuint)i);
            glVertexAttribPointer((GLuint)i, sizes[i], GL_FLOAT, GL_FALSE,
                                  bytes,
                                  (const void *)(offset * sizeof(float)));
            offset += (size_t)sizes[i];
        }
    }
    glBindVertexArray(0);
    s_gl.town_content = town->content;
    s_gl.town_vertices = town->vertices;
    s_gl.town_surface_from = town->surface_from;
    s_gl.town_has_walk = town->has_walk;
    return true;
}

/* Sends up to `budget` bytes of the triangles; true once all are there. */
static bool SendVertices(const Lufia2Hd2dTown *town, size_t *budget) {
    const size_t all = (size_t)town->vertices * LUFIA2_HD2D_TOWN_FLOATS *
                       sizeof(float);
    const size_t left = all - s_gl.town_sent;
    const size_t now = left < *budget ? left : *budget;
    glBindBuffer(GL_ARRAY_BUFFER, s_gl.town_vbo);
    glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)s_gl.town_sent,
                    (GLsizeiptr)now, (const uint8_t *)town->v + s_gl.town_sent);
    *budget -= now;
    s_gl.town_sent += now;
    return s_gl.town_sent == all;
}

/* The same for the pictures, whole rows at a time, premultiplied so that a
 * filtered edge stays clean. */
static bool SendAtlas(const Lufia2Hd2dTown *town, size_t *budget) {
    const size_t row = (size_t)town->tex_w * 4u;
    const size_t all = row * town->tex_h * town->textures;
    if (!s_gl.town_atlas) {
        glGenTextures(1, &s_gl.town_atlas);
        glBindTexture(GL_TEXTURE_2D_ARRAY, s_gl.town_atlas);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER,
                        GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER,
                        GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S,
                        GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T,
                        GL_CLAMP_TO_EDGE);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, (GLsizei)town->tex_w,
                     (GLsizei)town->tex_h, (GLsizei)town->textures, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, s_gl.town_atlas);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    while (s_gl.town_sent < all && *budget) {
        const size_t line = s_gl.town_sent / row;
        const size_t layer = line / town->tex_h, y = line % town->tex_h;
        size_t rows = *budget / row + 1u;
        if (rows > town->tex_h - y)
            rows = town->tex_h - y;
        const size_t bytes = rows * row;
        const uint8_t *from = town->ready_texels
                                  ? town->ready_texels + s_gl.town_sent : NULL;
        uint8_t *made = NULL;
        if (!from) {
            made = (uint8_t *)malloc(bytes);
            if (!made)
                return false;
            Lufia2Hd2dTownPremultiply(made, town->texels + s_gl.town_sent,
                                      rows * town->tex_w);
            from = made;
        }
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, (GLint)y, (GLint)layer,
                        (GLsizei)town->tex_w, (GLsizei)rows, 1, GL_RGBA,
                        GL_UNSIGNED_BYTE, from);
        free(made);
        s_gl.town_sent += bytes;
        *budget -= bytes < *budget ? bytes : *budget;
    }
    return s_gl.town_sent == all;
}

static void PutTownTiles(const Lufia2Hd2dTown *town, int tx, int ty,
                         unsigned count,
                         const Lufia2Hd2dTilePatch *const *patches);
static float TownStandLift(const Lufia2Hd2dTown *town, float map_x,
                           float map_row, bool low);

enum { TOWN_RUN = 32 };         /* tiles side by side drawn at once */

/* Every tile the game had drawn anew goes back to what was built. */
static void RestoreTown(const Lufia2Hd2dTown *town) {
    if (!s_gl.town_touched)
        return;
    static const Lufia2Hd2dTilePatch *const kNone[TOWN_RUN];
    glBindTexture(GL_TEXTURE_2D_ARRAY, s_gl.town_atlas);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    for (unsigned y = 0; y < town->tiles_high; y++) {
        const uint8_t *touched =
            s_gl.town_touched + (size_t)y * town->tiles_wide;
        for (unsigned x = 0; x < town->tiles_wide;) {
            unsigned n = 0;
            while (x + n < town->tiles_wide && n < TOWN_RUN && touched[x + n])
                n++;
            if (n)
                PutTownTiles(town, (int)x, (int)y, n, kNone);
            x += n ? n : 1u;
        }
    }
    free(s_gl.town_shown);
    free(s_gl.town_asked);
    free(s_gl.town_touched);
    s_gl.town_shown = s_gl.town_asked = NULL;
    s_gl.town_touched = NULL;
}

/* The town from straight above, as built: what stands in the sun's way and
 * what shades the ground beside it. */
static void TownAbove(const Lufia2Hd2dTown *town) {
    const char *tune = getenv("LUFIA2_HD2D_TOWN3D_SUN");
    if (tune)
        sscanf(tune, "%f,%f", &kTownSunAzimuth, &kTownSunHeight);
    TownLightFrom(town, kTownSunAzimuth, kTownSunHeight);
    s_gl.town_key_sun = false;
    const float *lo = town->lo, *hi = town->hi;
    /* From straight above: x and z to a square, the highest nearest. */
    const float x0 = lo[0] - 8.0f, z0 = lo[2] - 8.0f;
    const float side = fmaxf(hi[0] - lo[0], hi[2] - lo[2]) + 16.0f;
    const float y0 = lo[1] - 1.0f, dy = hi[1] - lo[1] + 2.0f;
    const float top[16] = {
        2.0f / side, 0.0f, 0.0f, -1.0f - 2.0f * x0 / side,
        0.0f, 0.0f, 2.0f / side, -1.0f - 2.0f * z0 / side,
        0.0f, -2.0f / dy, 0.0f, 1.0f + 2.0f * y0 / dy,
        0.0f, 0.0f, 0.0f, 1.0f};
    const TownMat above = TownRows(top);
    s_gl.town_top_box[0] = x0;
    s_gl.town_top_box[1] = z0;
    s_gl.town_top_box[2] = 1.0f / side;
    s_gl.town_top_y[0] = y0;
    s_gl.town_top_y[1] = dy;
    s_gl.town_height =
        TownDepthMap(town, &above, s_gl.town_height, TOWN_HEIGHT_SIZE, false,
                     s_gl.town_right, false, false, NULL);
}

static void EnsureSun(const Lufia2Hd2dTown *town);

/* Brings the town in s_gl's fields further: up to `budget` bytes sent, and
 * of the drawing one thing a call unless there is no hurry to spare
 * (`all`). True once it is whole; false with a stage it cannot pass only
 * where there is no memory. */
static bool BuildTown(const Lufia2Hd2dTown *town, size_t budget, bool all) {
    if (s_gl.town_stage == TOWN_NONE) {
        if (!StartTown(town))
            return false;
        s_gl.town_stage = TOWN_VERTICES;
        s_gl.town_sent = 0;
    }
    if (s_gl.town_stage == TOWN_VERTICES) {
        if (!SendVertices(town, &budget))
            return false;
        s_gl.town_stage = TOWN_ATLAS;
        s_gl.town_sent = 0;
    }
    if (s_gl.town_stage == TOWN_ATLAS) {
        if (!budget || !SendAtlas(town, &budget))
            return false;
        s_gl.town_stage = TOWN_RESTORE;
        if (!all)
            return false;
    }
    if (s_gl.town_stage == TOWN_RESTORE) {
        RestoreTown(town);
        s_gl.town_stage = TOWN_ABOVE;
    }
    if (s_gl.town_stage == TOWN_ABOVE) {
        TownAbove(town);
        TownNoneStale();
        s_gl.town_maps_hold = false;
        s_gl.town_fresh = true;
        s_gl.town_stage = TOWN_LIGHT;
        if (!all)
            return false;
    }
    if (s_gl.town_stage == TOWN_LIGHT) {
        /* Ahead of its first picture: a town's sun map as built, of which
         * then only what the game shows otherwise is drawn again; for the
         * rooms of a house, which are lit as they are shown, a map to do
         * that in. A scene with doors or walls cut away is rooms. */
        if (!all && (town->door_count || town->cast_count)) {
            if (!s_gl.town_key)
                s_gl.town_key = TakeDepth(TOWN_SHADOW_SIZE, true);
        } else if (!all) {
            EnsureSun(town);
        }
        s_gl.town_stage = TOWN_WHOLE;
    }
    return true;
}

/* The scene whenever it comes up: its triangles and land beyond them, its
 * pictures, and the view from above, which holds as long as the town stands
 * still. What was made ready ahead, or kept, is only put in place. */
static bool EnsureTown(const Lufia2Hd2dTown *town) {
    if (!EnsureTownPrograms())
        return false;
    if (s_gl.town_generation == town->generation)
        return true;
    if (s_gl.town_content)
        LeaveTown();
    if (s_gl.town_content != town->content) {
        TownObjects *kept = KeptTown(town->content);
        s_gl.town_used = ++s_gl.town_clock;
        SwapTown(kept);
    }
    s_gl.town_generation = 0;
    /* The rooms' cells stay uploaded; what was made for them goes. */
    s_gl.town_hide_generation = 0;
    s_gl.town_light_count = 0;
    if (!BuildTown(town, SIZE_MAX, true))
        return false;
    s_gl.town_generation = town->generation;
    return true;
}

/* The next step of the town that is to come. */
static void TownAhead(const Lufia2Hd2dTown *town) {
    TownObjects *kept = KeptTown(town->content);
    if (kept->town_content == town->content &&
        kept->town_stage == TOWN_WHOLE)
        return;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    SwapTown(kept);
    BuildTown(town, TOWN_SLICE, false);
    s_gl.town_used = ++s_gl.town_clock;
    SwapTown(kept);
}

void Lufia2Hd2dGlAhead(void) {
    const Lufia2Hd2dTown *town = Lufia2Hd2dTownComing();
    if (town && town->content == s_gl.town_content)
        town = NULL;
    if (s_gl.failed || s_gl.town_failed || (s_gl.ready && !town))
        return;
    const uint64_t since = Lufia2Hd2dPerfNow();
    /* What the presenter has set up for the picture of this frame, which
     * is yet to be drawn, not always here. */
    GLint viewport[4], vao = 0, buffer = 0, program = 0, texture = 0;
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &buffer);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    if (!s_gl.ready) {
        if (EnsureReady() && EnsureTownPrograms())
            MakeDepths();
    } else if (town) {
        TownAhead(town);
    }
    glBindVertexArray((GLuint)vao);
    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)buffer);
    glUseProgram((GLuint)program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)texture);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    Lufia2Hd2dPerfAdd(LUFIA2_HD2D_PERF_AHEAD, since);
}

/* The sun's depth map, over all of the town: made once a scene, and again
 * where tiles have changed. */
static void EnsureSun(const Lufia2Hd2dTown *town) {
    if (s_gl.town_sunny)
        return;
    if (s_gl.town_key_sun) {     /* a room's key light stood there */
        TownLightFrom(town, kTownSunAzimuth, kTownSunHeight);
        s_gl.town_key_sun = false;
        s_gl.town_maps_hold = false;
    }
    TownMat mvp;
    memcpy(mvp.m, s_gl.town_sun_mvp, sizeof mvp.m);
    s_gl.town_shadow = TownDepthMap(
        town, &mvp, s_gl.town_shadow, TOWN_SHADOW_SIZE, true, s_gl.town_right,
        false, false, s_gl.town_maps_hold ? s_gl.town_stale : NULL);
    s_gl.town_sunny = true;
    s_gl.town_maps_hold = true;
    TownNoneStale();
}

/* A shadow sampler must have a depth map to look at even where it is never
 * asked: one texel, lit. */
static GLuint NoShadow(void) {
    if (!s_gl.town_no_shadow) {
        const float one = 1.0f;
        glGenTextures(1, &s_gl.town_no_shadow);
        glBindTexture(GL_TEXTURE_2D, s_gl.town_no_shadow);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, 1, 1, 0,
                     GL_DEPTH_COMPONENT, GL_FLOAT, &one);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE,
                        GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    }
    return s_gl.town_no_shadow;
}

static bool IsCave(const Lufia2Hd2dTown *town) {
    static bool tuned;
    if (!tuned) {
        const char *tune = getenv("LUFIA2_HD2D_CAVE_LIGHT");
        if (tune)
            sscanf(tune, "%f,%f,%f,%f,%f", &kCaveAmbient, &kCaveKey,
                   &kCaveFire, &kCaveFireReach, &kCaveLava);
        tuned = true;
    }
    return kCaveAmbient > 0.0f && town->map_id < 256u &&
           memchr(kCaves, (int)town->map_id, sizeof kCaves) != NULL;
}

/* Where a cave's lava lies, seen from straight above, a texel for 8 x 8 map
 * pixels: level faces whose picture is red hot there. Blurred it is the glow
 * on what stands round it. */
static void EnsureLava(const Lufia2Hd2dTown *town,
                       const Lufia2Hd2dGround *ground, bool masked) {
    enum { PICTURE = 4, REACH = 9 };
    s_gl.cave = IsCave(town);
    memset(s_gl.lava_box, 0, sizeof s_gl.lava_box);
    if (!s_gl.cave || town->textures <= PICTURE)
        return;
    const int wide = (int)town->tex_w, high = (int)town->tex_h;
    const int w = wide / 8 + 8, h = high / 8 + 8;
    const uint8_t *full =
        town->texels + (size_t)wide * (size_t)high * 4u * PICTURE;
    uint8_t *hot = (uint8_t *)calloc((size_t)w * (size_t)h, 1);
    float *glow = (float *)calloc((size_t)w * (size_t)h * 2u, sizeof(float));
    uint8_t *texels = (uint8_t *)malloc((size_t)w * (size_t)h * 2u);
    float height = 0.0f;
    unsigned cells = 0;
    if (!hot || !glow || !texels)
        goto done;
    for (unsigned t = 0; t + 2u < town->vertices; t += 3) {
        const float *a = town->v + (size_t)t * LUFIA2_HD2D_TOWN_FLOATS;
        const float *b = a + LUFIA2_HD2D_TOWN_FLOATS;
        const float *c = b + LUFIA2_HD2D_TOWN_FLOATS;
        if (a[7] < 0.9f)
            continue;
        const float den = (b[2] - c[2]) * (a[0] - c[0]) +
                          (c[0] - b[0]) * (a[2] - c[2]);
        if (fabsf(den) < 1e-4f)
            continue;
        const int x0 = (int)floorf(fminf(a[0], fminf(b[0], c[0])) / 8.0f);
        const int x1 = (int)ceilf(fmaxf(a[0], fmaxf(b[0], c[0])) / 8.0f);
        const int z0 = (int)floorf(fminf(a[2], fminf(b[2], c[2])) / 8.0f);
        const int z1 = (int)ceilf(fmaxf(a[2], fmaxf(b[2], c[2])) / 8.0f);
        for (int z = z0 < 0 ? 0 : z0; z < z1 && z < h; z++)
            for (int x = x0 < 0 ? 0 : x0; x < x1 && x < w; x++) {
                const float px = (float)x * 8.0f + 4.2f;
                const float pz = (float)z * 8.0f + 4.3f;
                const float i = ((b[2] - c[2]) * (px - c[0]) +
                                 (c[0] - b[0]) * (pz - c[2])) / den;
                const float j = ((c[2] - a[2]) * (px - c[0]) +
                                 (a[0] - c[0]) * (pz - c[2])) / den;
                const float k = 1.0f - i - j;
                if (i < 0.0f || j < 0.0f || k < 0.0f || hot[z * w + x])
                    continue;
                const int u = (int)(i * a[3] + j * b[3] + k * c[3]) & ~7;
                const int r = (int)(i * a[4] + j * b[4] + k * c[4]) & ~7;
                if (u < 0 || r < 0 || u + 8 > wide || r + 8 > high)
                    continue;
                if (masked && ground->hidden) {
                    const unsigned cx = (unsigned)u / 16u, cy = (unsigned)r / 16u;
                    if (cx >= ground->cells_wide || cy >= ground->cells_high ||
                        ground->hidden[(size_t)cy * ground->cells_wide + cx])
                        continue;
                }
                int red = 0;
                for (int q = 0; q < 64; q++) {
                    const uint8_t *p =
                        full + ((size_t)(r + q / 8) * (size_t)wide +
                                (size_t)(u + q % 8)) * 4u;
                    red += p[0] >= 90 && p[0] > 2 * p[1] - 20 && p[0] > 3 * p[2];
                }
                if (red < 30)
                    continue;
                hot[z * w + x] = 1;
                height += i * a[1] + j * b[1] + k * c[1];
                cells++;
            }
    }
    /* A rug is red too; lava is a pool. */
    if (cells < 24u)
        goto done;
    /* Softly out to REACH cells each way, across, then along. */
    for (int pass = 0; pass < 2; pass++)
        for (int z = 0; z < h; z++)
            for (int x = 0; x < w; x++) {
                float sum = 0.0f;
                for (int d = -REACH; d <= REACH; d++) {
                    const int nx = pass ? x : x + d, nz = pass ? z + d : z;
                    if (nx < 0 || nz < 0 || nx >= w || nz >= h)
                        continue;
                    const size_t at = (size_t)nz * (size_t)w + (size_t)nx;
                    sum += (pass ? glow[at] : (float)hot[at]) *
                           expf(-(float)(d * d) / 18.0f) * 0.133f;
                }
                glow[(size_t)(z * w + x) + (pass ? (size_t)(w * h) : 0u)] = sum;
            }
    for (int i = 0; i < w * h; i++) {
        texels[i * 2] = (uint8_t)(fminf(
            1.0f, 1.5f * sqrtf(glow[w * h + i]) * fminf(1.0f, 6.0f * glow[w * h + i])) * 255.0f);
        texels[i * 2 + 1] = hot[i] ? 255u : 0u;
    }
    if (!s_gl.lava_texture)
        glGenTextures(1, &s_gl.lava_texture);
    glBindTexture(GL_TEXTURE_2D, s_gl.lava_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, w, h, 0, GL_RG, GL_UNSIGNED_BYTE,
                 texels);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    s_gl.lava_box[2] = 1.0f / ((float)w * 8.0f);
    s_gl.lava_box[3] = 1.0f / ((float)h * 8.0f);
    s_gl.lava_height = height / (float)cells;
    if (getenv("LUFIA2_HD2D_TOWN3D_LIGHTS"))
        fprintf(stderr, "[hd2d] lava: %u cells, %.0f px high\n", cells,
                (double)s_gl.lava_height);
done:
    free(hot);
    free(glow);
    free(texels);
}

/* On a map of rooms: the cells of the rooms not shown, uploaded whenever
 * they change, and for the room that is shown the view from above (for
 * its shade and for what stands in a window's light) and its lights. */
static void EnsureRoom(const Lufia2Hd2dTown *town,
                       const Lufia2Hd2dGround *ground) {
    const bool masked = ground->hidden && ground->cells_wide &&
                        ground->cells_high;
    uint64_t key = 1469598103934665603ull;
    if (masked) {
        const size_t cells = (size_t)ground->cells_wide * ground->cells_high;
        key ^= (uint64_t)ground->cells_wide << 32 | ground->cells_high;
        key *= 1099511628211ull;
        for (size_t i = 0; i < cells; i++) {
            key ^= ground->hidden[i] ? 1u : 0u;
            key *= 1099511628211ull;
        }
    }
    if (s_gl.town_hide_generation == town->generation &&
        s_gl.town_masked == masked && (!masked || s_gl.town_hide_key == key))
        return;
    /* The same room, but for tiles drawn anew: only where those show. */
    const bool same = s_gl.town_maps_hold && s_gl.town_key_sun &&
                      s_gl.town_masked == masked &&
                      (!masked || s_gl.town_hide_key == key);
    const float *stale = same ? s_gl.town_stale : NULL;
    if (masked && !same) {
        const size_t cells = (size_t)ground->cells_wide * ground->cells_high;
        uint8_t *texels = (uint8_t *)malloc(cells);
        if (!texels)
            return;
        for (size_t i = 0; i < cells; i++)
            texels[i] = ground->hidden[i] ? 255u : 0u;
        if (!s_gl.town_hide)
            glGenTextures(1, &s_gl.town_hide);
        glBindTexture(GL_TEXTURE_2D, s_gl.town_hide);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, (GLsizei)ground->cells_wide,
                     (GLsizei)ground->cells_high, 0, GL_RED,
                     GL_UNSIGNED_BYTE, texels);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        free(texels);
        s_gl.town_hide_wide = ground->cells_wide;
        s_gl.town_hide_high = ground->cells_high;
    }
    s_gl.town_masked = masked;
    s_gl.town_hide_key = key;
    s_gl.town_hide_generation = town->generation;

    /* The view from above again, of the room alone. */
    {
        const float x0 = s_gl.town_top_box[0], z0 = s_gl.town_top_box[1];
        const float side = 1.0f / s_gl.town_top_box[2];
        const float y0 = s_gl.town_top_y[0], dy = s_gl.town_top_y[1];
        const float top[16] = {
            2.0f / side, 0.0f, 0.0f, -1.0f - 2.0f * x0 / side,
            0.0f, 0.0f, 2.0f / side, -1.0f - 2.0f * z0 / side,
            0.0f, -2.0f / dy, 0.0f, 1.0f + 2.0f * y0 / dy,
            0.0f, 0.0f, 0.0f, 1.0f};
        const TownMat above = TownRows(top);
        s_gl.town_height = TownDepthMap(
            town, &above, s_gl.town_height, TOWN_HEIGHT_SIZE, false,
            s_gl.town_right, masked, false, stale);
    }
    /* The key light from the front left, over the room alone, with the
     * cut-away front wall at its full height: the sun's fields hold it,
     * so the sprites throw their shadows its way too. */
    {
        const char *tune = getenv("LUFIA2_HD2D_ROOM_KEY");
        if (tune)
            sscanf(tune, "%f,%f,%f", &kRoomKey, &kRoomKeyAzimuth,
                   &kRoomKeyHeight);
        if (kRoomKey <= 0.0f)
            GiveDepth(&s_gl.town_key, true);
        if (kRoomKey > 0.0f) {
            TownLightFrom(town, kRoomKeyAzimuth, kRoomKeyHeight);
            s_gl.town_key_sun = true;
            s_gl.town_sunny = false;
            TownMat key;
            memcpy(key.m, s_gl.town_sun_mvp, sizeof key.m);
            s_gl.town_key = TownDepthMap(town, &key, s_gl.town_key,
                                         TOWN_SHADOW_SIZE, true,
                                         s_gl.town_right, masked, true, stale);
        }
    }
    s_gl.town_maps_hold = true;
    TownNoneStale();
    if (same)
        return;
    const uint64_t since = Lufia2Hd2dPerfNow();
    s_gl.town_light_count = Lufia2Hd2dTownLights(
        town, masked ? ground->hidden : NULL, ground->cells_wide,
        ground->cells_high, s_gl.town_lights,
        (unsigned)(sizeof s_gl.town_lights / sizeof s_gl.town_lights[0]));
    EnsureLava(town, ground, masked);
    Lufia2Hd2dPerfAdd(LUFIA2_HD2D_PERF_LIGHTS, since);
    /* The doors of the room shown: the cell just inside each one's outer
     * end not hidden. */
    s_gl.room_door_count = 0;
    for (unsigned i = 0; i < town->door_count && s_gl.room_door_count < 4;
         i++) {
        const float *d = town->doors + (size_t)i * 4u;
        const int cx = (int)floorf((d[0] + d[1]) * 0.5f / 16.0f);
        const int cy = (int)floorf((d[2] - 4.0f) / 16.0f);
        if (masked && ground->hidden &&
            (cx < 0 || cy < 0 || cx >= (int)ground->cells_wide ||
             cy >= (int)ground->cells_high ||
             ground->hidden[(size_t)cy * ground->cells_wide + (size_t)cx]))
            continue;
        /* On a raised floor (map 67) it is as much higher, and further to
         * the front than its row in the picture. */
        s_gl.room_door_floor[s_gl.room_door_count] =
            fmaxf(TownStandLift(town, (d[0] + d[1]) * 0.5f, d[2] - 4.0f, false),
                  0.0f);
        memcpy(s_gl.room_doors[s_gl.room_door_count++], d, 4 * sizeof(float));
    }
    if (getenv("LUFIA2_HD2D_TOWN3D_LIGHTS")) {
        for (unsigned i = 0; i < s_gl.town_light_count; i++) {
            const Lufia2Hd2dTownLight *l = &s_gl.town_lights[i];
            fprintf(stderr,
                    "[hd2d] room light %u: %s, %u px, x %.1f-%.1f "
                    "y %.1f-%.1f z %.1f-%.1f, picture %.0f,%.0f-%.0f,%.0f\n",
                    i, l->kind == LUFIA2_HD2D_LIGHT_FLAME ? "fire" : "window",
                    l->pixels, l->lo[0], l->hi[0], l->lo[1], l->hi[1],
                    l->lo[2], l->hi[2], l->uv[0], l->uv[1], l->uv[2],
                    l->uv[3]);
        }
    }
}

/* The time of a part of the frame (LUFIA2_HD2D_PERF), with the GPU's share
 * where that is asked for. */
static uint64_t PerfBegin(void) {
    if (Lufia2Hd2dPerfFinishes())
        glFinish();
    return Lufia2Hd2dPerfNow();
}

static void PerfEnd(Lufia2Hd2dPerfPart part, uint64_t from) {
    if (Lufia2Hd2dPerfFinishes())
        glFinish();
    Lufia2Hd2dPerfAdd(part, from);
}

/* The water everything is seen through (Lufia2Hd2dGround's `veil`), as it is
 * now, for SetTownLight. */
static void TakeVeil(const Lufia2Hd2dGround *ground) {
    /* Whether something higher stands close by is read from straight above.
     * Up a tower there always does: the gallery far overhead. Its wall would
     * be dim from top to bottom; the sun's shadows do it alone there. */
    s_gl.town_ao = ground->far_third ? 0.0f : 0.4f;
    memset(s_gl.veil_box, 0, sizeof s_gl.veil_box);
    if (!s_gl.veil_texture) {
        glGenTextures(1, &s_gl.veil_texture);
        Bind(1, s_gl.veil_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    Bind(1, s_gl.veil_texture);
    if (!ground->veil)
        return;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)(ground->tiles_wide * 8u),
                 (GLsizei)(ground->tiles_high * 8u), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 ground->veil);
    s_gl.veil_box[0] = (float)(ground->map_x + ground->origin_x);
    s_gl.veil_box[1] = (float)(ground->map_y + ground->origin_y);
    s_gl.veil_box[2] = (float)(ground->tiles_wide * 8u);
    s_gl.veil_box[3] = (float)(ground->tiles_high * 8u);
    s_gl.veil_mix[0] = ground->veil_share;
    /* About the middle of the floors; on map CC it ends where the floor does,
     * which is at 0: any higher and it would stick out over the front. */
    s_gl.veil_mix[1] = ground->sprites_dry ? 0.0f : 24.0f;
    s_gl.veil_mix[2] = ground->open_water ? 1.0f : 0.0f;
}

static void SetTownLight(const Program *p, const TownMat *mvp,
                         const float eye[3], const float haze[4],
                         const float focus[4], float lit, bool plain,
                         bool sprites_cast) {
    SetMat(p, "u_mvp", mvp);
    glUniformMatrix4fv(Uniform(p, "u_sun_mvp"), 1, GL_FALSE,
                       s_gl.town_sun_mvp);
    Set3f(p, "u_sun", s_gl.town_sun);
    Set2f(p, "u_shadow_px", s_gl.town_shadow_px[0], s_gl.town_shadow_px[1]);
    glUniform3fv(Uniform(p, "u_top_box"), 1, s_gl.town_top_box);
    Set2f(p, "u_top_y", s_gl.town_top_y[0], s_gl.town_top_y[1]);
    /* Sunlight a touch warm; shadow a little darker and cooler. */
    const float shade[3] = {0.70f, 0.72f, 0.82f};
    const float sun_colour[3] = {1.04f, 1.01f, 0.95f};
    Set3f(p, "u_shade", shade);
    Set3f(p, "u_sun_colour", sun_colour);
    Set1f(p, "u_ao", s_gl.town_ao);
    Set1f(p, "u_lit", lit);
    Set3f(p, "u_eye", eye);
    glUniform4fv(Uniform(p, "u_haze"), 1, haze);
    /* Linear colours: a cool blue haze, gold towards the sun. */
    const float cool[3] = {0.30f, 0.43f, 0.66f};
    const float gold[3] = {1.00f, 0.62f, 0.24f};
    Set3f(p, "u_haze_cool", cool);
    Set3f(p, "u_haze_gold", gold);
    const float glow[3] = {-0.08f, 1.12f, 0.80f};
    Set3f(p, "u_glow", glow);
    glUniform4fv(Uniform(p, "u_focus"), 1, focus);
    Set2f(p, "u_target", (float)s_gl.width, (float)s_gl.height);
    Set1f(p, "u_plain", plain ? 1.0f : 0.0f);
    Set1i(p, "u_shadow", 6);
    Set1i(p, "u_height", 7);
    glUniformMatrix4fv(Uniform(p, "u_cast_mvp"), 1, GL_FALSE,
                       s_gl.town_cast_mvp);
    Set3f(p, "u_cast_px", (const float[3]){s_gl.town_cast_px[0],
                                           s_gl.town_cast_px[1],
                                           sprites_cast ? 1.0f : 0.0f});
    Set1i(p, "u_cast_map", 4);
    Set1i(p, "u_veil", 1);
    glUniform4fv(Uniform(p, "u_veil_box"), 1, s_gl.veil_box);
    Set3f(p, "u_veil_mix", s_gl.veil_mix);
}

/* The light of a room on `p`, or none (`room` false: the sun's). */
static void SetRoomLight(const Program *p, bool room, double time) {
    Set1f(p, "u_room", room ? 1.0f : 0.0f);
    if (!room)
        return;
    float box[12][4], at[12][4], uv[12][4], flame[12][4], flame_uv[12][4];
    int windows = 0, flames = 0;
    memset(box, 0, sizeof box);
    memset(at, 0, sizeof at);
    memset(uv, 0, sizeof uv);
    memset(flame, 0, sizeof flame);
    memset(flame_uv, 0, sizeof flame_uv);
    for (unsigned i = 0; i < s_gl.town_light_count; i++) {
        const Lufia2Hd2dTownLight *l = &s_gl.town_lights[i];
        if (l->kind == LUFIA2_HD2D_LIGHT_FLAME && flames < 12) {
            /* Just in front of the face the flames are drawn on. */
            flame[flames][0] = (l->lo[0] + l->hi[0]) * 0.5f;
            flame[flames][1] = (l->lo[1] + l->hi[1]) * 0.5f;
            flame[flames][2] = l->hi[2] + 3.0f;
            flame[flames][3] = s_gl.cave ? kCaveFireReach : kRoomFireReach;
            if (l->cold)
                flame[flames][3] = -flame[flames][3];
            memcpy(flame_uv[flames], l->uv, sizeof l->uv);
            flames++;
        } else if (l->kind == LUFIA2_HD2D_LIGHT_WINDOW && windows < 12) {
            box[windows][0] = l->lo[0] - 0.5f;
            box[windows][1] = l->hi[0] + 0.5f;
            box[windows][2] = l->lo[1] - 0.5f;
            box[windows][3] = l->hi[1] + 0.5f;
            at[windows][0] = (l->lo[2] + l->hi[2]) * 0.5f;
            at[windows][1] = fminf((float)l->pixels / kRoomLargeWindow,
                                   1.5f);
            memcpy(uv[windows], l->uv, sizeof l->uv);
            windows++;
        }
    }
    float dir[3] = {kRoomWindowDir[0], kRoomWindowDir[1], kRoomWindowDir[2]};
    TownNorm(dir);
    const bool cave = s_gl.cave;
    const float ambient[3] = {
        cave ? kCaveAmbient * 0.86f : kRoomAmbient,
        cave ? kCaveAmbient : kRoomAmbient * 0.98f,
        cave ? kCaveAmbient * 1.24f : kRoomAmbient * 0.96f};
    const float daylight[3] = {kRoomWindow * 0.97f, kRoomWindow * 0.99f,
                               kRoomWindow};
    const float heat = cave ? kCaveFire : kRoomFire;
    const float fire[3] = {heat, heat * 0.56f, heat * 0.24f};
    Set3f(p, "u_room_ambient", ambient);
    const float key = s_gl.town_key ? (cave ? kCaveKey : kRoomKey) : 0.0f;
    Set3f(p, "u_room_key",
          cave ? (const float[3]){key * 0.88f, key, key * 1.16f}
               : (const float[3]){key * 1.02f, key, key * 0.94f});
    Bind(3, s_gl.lava_texture);
    Set1i(p, "u_lava", 3);
    glUniform4fv(Uniform(p, "u_lava_box"), 1, s_gl.lava_box);
    glUniform4f(Uniform(p, "u_lava_light"), kCaveLava, kCaveLava * 0.34f,
                kCaveLava * 0.10f, s_gl.lava_height);
    {
        static bool tuned;
        if (!tuned) {
            const char *tune = getenv("LUFIA2_HD2D_ROOM_DOOR");
            if (tune)
                sscanf(tune, "%f,%f,%f,%f", &kRoomDoor, &kRoomDoorSpread,
                       &kRoomDoorReach, &kRoomDoorHeight);
            tuned = true;
        }
        const int doors = kRoomDoor > 0.0f ? s_gl.room_door_count : 0;
        glUniform1i(Uniform(p, "u_doors"), doors);
        glUniform4fv(Uniform(p, "u_door"), 4, &s_gl.room_doors[0][0]);
        glUniform4fv(Uniform(p, "u_door_floor"), 1, s_gl.room_door_floor);
        glUniform4f(Uniform(p, "u_door_light"), kRoomDoor * 1.02f,
                    kRoomDoor, kRoomDoor * 0.96f, kRoomDoorHeight);
        glUniform2f(Uniform(p, "u_door_cone"),
                    tanf(kRoomDoorSpread * 3.14159265f / 180.0f),
                    kRoomDoorReach > 1.0f ? kRoomDoorReach : 1.0f);
    }
    glUniform1i(Uniform(p, "u_windows"), windows);
    glUniform4fv(Uniform(p, "u_window_box"), 12, &box[0][0]);
    glUniform4fv(Uniform(p, "u_window_at"), 12, &at[0][0]);
    glUniform4fv(Uniform(p, "u_window_uv"), 12, &uv[0][0]);
    Set3f(p, "u_window_dir", dir);
    Set3f(p, "u_window_light", daylight);
    Set3f(p, "u_window_fill",
          (const float[3]){kRoomWindowGlow, kRoomWindowReach, 0.0f});
    glUniform1i(Uniform(p, "u_flames"), flames);
    glUniform4fv(Uniform(p, "u_flame"), 12, &flame[0][0]);
    glUniform4fv(Uniform(p, "u_flame_uv"), 12, &flame_uv[0][0]);
    Set3f(p, "u_flame_light", fire);
    Set1f(p, "u_clock", (float)fmod(time, 1000.0));
}

/* The sprites' shadows: each sprite turned to face the sun, as the trees
 * are, seen from the sun over the part of the town in the picture. A
 * sprite takes no shadow of its own or of another; the town takes theirs.
 * The turned sprites are in the reflections' batch, vertices of them. */
static bool TownCastShadows(const Lufia2Hd2dScene *scene, int vertices) {
    if (!vertices)
        return false;
    if (!s_gl.town_cast_map) {
        glGenTextures(1, &s_gl.town_cast_map);
        glBindTexture(GL_TEXTURE_2D, s_gl.town_cast_map);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, TOWN_CAST_SIZE,
                     TOWN_CAST_SIZE, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE,
                        GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glGenFramebuffers(1, &s_gl.town_cast_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, s_gl.town_cast_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                               GL_TEXTURE_2D, s_gl.town_cast_map, 0);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) !=
            GL_FRAMEBUFFER_COMPLETE) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glDeleteFramebuffers(1, &s_gl.town_cast_fbo);
            glDeleteTextures(1, &s_gl.town_cast_map);
            s_gl.town_cast_fbo = s_gl.town_cast_map = 0;
            return false;
        }
    }
    /* The sun's view over the picture's part of the map, and as far past
     * it as there are sprites, from below its lowest floor to above its
     * tallest sprite. */
    const Lufia2Hd2dGround *ground = &scene->ground;
    const float *sun = s_gl.town_sun;
    float west = 0.0f, north = 0.0f;
    float east = (float)scene->width, south = (float)scene->height;
    for (unsigned i = 0; i < scene->actor_count; i++) {
        const Lufia2Hd2dActor *actor = &scene->actor[i];
        west = fminf(west, (float)actor->x0);
        east = fmaxf(east, (float)actor->x1);
        north = fminf(north, (float)actor->y0);
        south = fmaxf(south, (float)actor->foot);
    }
    const float lo[3] = {(float)ground->map_x + west - 32.0f, -48.0f,
                         (float)ground->map_y + north - 32.0f};
    const float hi[3] = {(float)ground->map_x + east + 32.0f, 96.0f,
                         (float)ground->map_y + south + 64.0f};
    const float mid[3] = {(lo[0] + hi[0]) * 0.5f, 0.0f,
                          (lo[2] + hi[2]) * 0.5f};
    const float eye[3] = {mid[0] + sun[0] * 2000.0f, sun[1] * 2000.0f,
                          mid[2] + sun[2] * 2000.0f};
    const TownMat view = TownLookAt(eye, mid);
    float bl[3] = {1e9f, 1e9f, 1e9f}, bh[3] = {-1e9f, -1e9f, -1e9f};
    for (int c = 0; c < 8; c++) {
        const float p[3] = {c & 1 ? hi[0] : lo[0], c & 2 ? hi[1] : lo[1],
                            c & 4 ? hi[2] : lo[2]};
        for (int k = 0; k < 3; k++) {
            const float value = view.m[k] * p[0] + view.m[4 + k] * p[1] +
                                view.m[8 + k] * p[2] + view.m[12 + k];
            if (value < bl[k]) bl[k] = value;
            if (value > bh[k]) bh[k] = value;
        }
    }
    const float half = fmaxf(bh[0] - bl[0], bh[1] - bl[1]) * 0.5f + 4.0f;
    const float cx = (bl[0] + bh[0]) * 0.5f, cy = (bl[1] + bh[1]) * 0.5f;
    const float n = -bh[2] - 4.0f, f = -bl[2] + 4.0f;
    const TownMat mvp = TownMul(
        TownBox(cx - half, cx + half, cy - half, cy + half, n, f), view);
    memcpy(s_gl.town_cast_mvp, mvp.m, sizeof mvp.m);
    s_gl.town_cast_px[0] = 1.0f / (2.0f * half);
    s_gl.town_cast_px[1] = 0.5f / (f - n);

    glBindFramebuffer(GL_FRAMEBUFFER, s_gl.town_cast_fbo);
    glViewport(0, 0, TOWN_CAST_SIZE, TOWN_CAST_SIZE);
    glClearDepth(1.0);
    glDepthMask(GL_TRUE);
    glClear(GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(1.5f, 2.0f);
    glUseProgram(s_gl.town_cast.id);
    SetMat(&s_gl.town_cast, "u_mvp", &mvp);
    Bind(0, s_gl.texture[1]);
    Set1i(&s_gl.town_cast, "u_actors", 0);
    SetCast(&s_gl.town_cast, scene);
    DrawBatch(&s_gl.town_cast, s_batches.reflections, vertices);
    glDisable(GL_POLYGON_OFFSET_FILL);
    return true;
}

/* A town built in 3D, seen from a camera that hangs over the party, with
 * the party and the townsfolk standing in it. */
/* Tiles of the town's pictures, side by side in one row, layer by layer
 * where that layer shows the map as drawn: as built (a patch NULL), or as
 * the map shows it now.
 * A layer of one picture takes the patch's lower layer, one of what stands
 * the layer it stands in, both the upper over the lower; where the patch
 * has no picture the ground and the filled copies keep what they had. */
/* The texels a tile keeps see-through while it shows the patch's words
 * (the scene's CUT1: the background a lever stone's drawing paints round
 * it, in each look of the lever), eight bytes of a bit per texel; NULL
 * where the scene cuts nothing out. An entry with a picture's number in the
 * column's high bits is for that picture alone, `layer` (a stake with a mesh
 * for each of its looks); 0 asks for no picture in particular. */
static const uint8_t *TownCut(const Lufia2Hd2dTown *town, int tx, int ty,
                              const Lufia2Hd2dTilePatch *patch,
                              unsigned layer) {
    if (layer > 4u)     /* the solid copies follow their own picture */
        layer -= 4u;
    for (unsigned c = 0; patch && c < town->cut_count; c++) {
        const uint8_t *e = town->cuts + (size_t)c * 16u;
        const int column = e[0] | e[1] << 8;
        if ((column == tx ||
             (layer && column == (tx | (int)(layer << 12)))) && (e[2] | e[3] << 8) == ty &&
            (e[4] | e[5] << 8) == patch->lower_word &&
            (e[6] | e[7] << 8) == patch->upper_word)
            return e + 8;
    }
    /* A look that lies flat wherever it comes up (column 0xffff): a floor
     * button under a bush that was cut down. */
    for (unsigned c = 0; patch && c < town->cut_count; c++) {
        const uint8_t *e = town->cuts + (size_t)c * 16u;
        if ((e[0] | e[1] << 8) == 0xffff &&
            (e[6] | e[7] << 8) == patch->upper_word)
            return e + 8;
    }
    return NULL;
}

/* As TownCut, for the ground itself: a hole with a shaft built under it (a
 * floor that gives way). Only entries meant for it, of picture 8. */
static const uint8_t *TownGroundCut(const Lufia2Hd2dTown *town, int tx, int ty,
                                    const Lufia2Hd2dTilePatch *patch) {
    for (unsigned c = 0; patch && c < town->cut_count; c++) {
        const uint8_t *e = town->cuts + (size_t)c * 16u;
        if ((e[0] | e[1] << 8) == (tx | 8 << 12) &&
            (e[2] | e[3] << 8) == ty &&
            (e[4] | e[5] << 8) == patch->lower_word &&
            (e[6] | e[7] << 8) == patch->upper_word)
            return e + 8;
    }
    return NULL;
}

/* The layers of the ground and of the lower layer (0, 1, 5: a bit each)
 * that show a tile's whole picture, the upper layer on the lower, and not
 * their own layer alone: water drawn on the upper layer over the foot of a
 * rock, which the builder lays in the pit as the lower layer. They hold
 * what the picture of the whole map (4) holds. */
static uint8_t TownWhole(const Lufia2Hd2dTown *town, size_t tx, size_t ty) {
    const uint8_t drawn = town->tile_drawn[ty * town->tiles_wide + tx];
    const size_t layer = (size_t)town->tex_h * town->tex_w * 4u;
    uint8_t whole = 0;
    if (!(drawn & 0x10u))
        return 0;
    for (unsigned k = 0; k < town->textures && k < 8u; k++) {
        if (!((0x23u & ~drawn) >> k & 1u))
            continue;
        unsigned y = 0;
        for (; y < 8u; y++) {
            const size_t row = ((ty * 8u + y) * town->tex_w + tx * 8u) * 4u;
            if (memcmp(town->texels + layer * k + row,
                       town->texels + layer * 4u + row, 8u * 4u))
                break;
        }
        if (y == 8u)
            whole |= (uint8_t)(1u << k);
    }
    return whole;
}

/* The maps draw shade on the floor in tiles of its own; the scene was built
 * without them, its own light throwing the shade. What the game lays down
 * later is not (0C, user, 2026-12-30: the lever that lets the water sink puts
 * two shade tiles on the bank, dark twice over): there the ground takes the
 * lit picture the scene has for the same tile elsewhere. NULL when it has
 * none; else the eight rows are `tex_w` texels apart. */
static const uint8_t *TownLitTwin(const Lufia2Hd2dTown *town, uint16_t word,
                                  const uint8_t *low) {
    static uint32_t content;
    static uint32_t where[0x10000];   /* a tile and one, 0 for none; the
                                       * priority bit left out: same picture */
    if (content != town->content) {
        content = town->content;
        memset(where, 0, sizeof where);
        const size_t tiles = (size_t)town->tiles_wide * town->tiles_high;
        for (size_t t = 0; t < tiles; t++)
            if (!(town->tile_drawn[t] & 0x0fu) &&
                !(town->tile_upper[t] & 0x03ffu) &&
                !where[town->tile_lower[t] & 0xdfffu])
                where[town->tile_lower[t] & 0xdfffu] = (uint32_t)t + 1u;
    }
    if (!where[word & 0xdfffu])
        return NULL;
    const size_t t = where[word & 0xdfffu] - 1u;
    const uint8_t *lit = town->texels +
        ((t / town->tiles_wide) * 8u * town->tex_w +
         (t % town->tiles_wide) * 8u) * 4u;
    unsigned dark = 0, light = 0;
    for (unsigned y = 0; y < 8u; y++)
        for (unsigned x = 0; x < 8u; x++) {
            const uint8_t *a = low + (y * 8u + x) * 4u;
            const uint8_t *b = lit + ((size_t)y * town->tex_w + x) * 4u;
            if (!a[3] || !b[3])
                return NULL;
            dark += a[0] + a[1] + a[2];
            light += b[0] + b[1] + b[2];
        }
    return light > dark ? lit : NULL;
}

static void PutTownTiles(const Lufia2Hd2dTown *town, int tx, int ty,
                         unsigned count,
                         const Lufia2Hd2dTilePatch *const *patches) {
    /* The layers they are drawn in, in one upload: a layer of a tile that
     * does not show the map as drawn takes what it was built with, as it
     * holds. */
    static uint8_t texels[8 * 8 * TOWN_RUN * 8 * 4];
    const uint8_t *drawn =
        town->tile_drawn + (size_t)ty * town->tiles_wide + (size_t)tx;
    if (s_gl.town_touched)
        memset(s_gl.town_touched + (size_t)ty * town->tiles_wide + (size_t)tx,
               1, count);
    uint8_t whole[TOWN_RUN];
    bool pit[TOWN_RUN];
    unsigned first = 8u, last = 0u;
    for (unsigned i = 0; i < count; i++) {
        pit[i] = patches[i] && town->flood_count &&
                 patches[i]->upper_word !=
                     town->tile_upper[(size_t)ty * town->tiles_wide +
                                      (size_t)tx + i] &&
                 Lufia2Hd2dTownFloods(town, tx + (int)i, ty);
        whole[i] = TownWhole(town, (size_t)tx + i, (size_t)ty);
        for (unsigned k = 0; k < town->textures && k < 8u; k++)
            if (((drawn[i] | whole[i]) >> k) & 1u) {
                if (k < first)
                    first = k;
                if (k > last)
                    last = k;
            }
    }
    /* The ground always goes along: it takes what the game puts on bare
     * floor (below) even on a tile that does not show the map as drawn,
     * and takes back what it was built with when the tile is again. */
    if (first == 8u)
        last = 0u;
    first = 0u;
    const size_t wide = (size_t)count * 8u;
    for (unsigned k = first; k <= last; k++)
        for (unsigned i = 0; i < count; i++) {
            const Lufia2Hd2dTilePatch *patch =
                ((drawn[i] | whole[i]) >> k) & 1u || k == 0u ? patches[i]
                                                             : NULL;
            /* What the scene cuts out of the tile in this look stays see-
             * through in what stands (in the ground only where a shaft was
             * built under it). */
            const uint8_t *cut =
                k ? TownCut(town, tx + (int)i, ty, patch, k)
                  : TownGroundCut(town, tx + (int)i, ty, patch);
            /* What stands is cut out of the tile whole in this look (a floor
             * switch pressed down): the ground shows all of it, flat. */
            bool sunk = false;
            if (!k && patch) {
                static const uint8_t all[8] = {255, 255, 255, 255,
                                               255, 255, 255, 255};
                const uint8_t *out =
                    TownCut(town, tx + (int)i, ty, patch, 0u);
                sunk = out && !memcmp(out, all, sizeof all);
            }
            /* A layer the map now leaves empty all over (a bush cut away, a
             * pot lifted, a pillar pushed on): the solid copies (5-7, what
             * the builder made up of a thing's back and sides) go empty
             * too, else a thing that went would leave them standing. */
            bool low_gone = false, up_gone = false;
            if (patch && k >= 5u) {
                low_gone = up_gone = true;
                for (unsigned p = 0; p < 64u; p++) {
                    if (patch->lower[p * 4u + 3u])
                        low_gone = false;
                    if (patch->upper[p * 4u + 3u])
                        up_gone = false;
                }
            }
            /* Drawn shade on the open floor, on either layer: the floor in
             * front goes to the upper one while water stands high. */
            const uint8_t *twin = NULL, *twin_up = NULL;
            if (patch && !(drawn[i] & 0x0eu) &&
                (k ? k == 4u && (whole[i] & 1u)
                   : ((drawn[i] | whole[i]) & 1u) != 0)) {
                twin = TownLitTwin(town, patch->lower_word, patch->lower);
                twin_up = TownLitTwin(town, patch->upper_word, patch->upper);
            }
            static const uint8_t black[4] = {0, 0, 0, 255};
            for (unsigned y = 0; y < 8u; y++)
                for (unsigned x = 0; x < 8u; x++) {
                    const uint8_t *was =
                        town->texels +
                        (((size_t)k * town->tex_h + (size_t)ty * 8u + y) *
                             town->tex_w +
                         ((size_t)tx + i) * 8u + x) * 4u;
                    const uint8_t *px = was;
                    if (patch) {
                        const uint8_t *low = patch->lower + (y * 8u + x) * 4u;
                        const uint8_t *up = patch->upper + (y * 8u + x) * 4u;
                        if (twin)
                            low = twin + ((size_t)y * town->tex_w + x) * 4u;
                        if (twin_up)
                            up = twin_up + ((size_t)y * town->tex_w + x) * 4u;
                        switch ((whole[i] >> k) & 1u ? 4u : k) {
                        case 1:
                            /* The floor of a pit whose water comes or goes:
                             * the game blends the last of it in with tiles
                             * of the upper layer. */
                            px = up[3] && pit[i] ? up : low;
                            break;
                        case 2: px = up; break;
                        case 3: px = up[3] ? up : low; break;
                        case 0:
                            /* The ground: the lower layer where it shows
                             * the map as drawn; and where the upper layer
                             * was bare when the scene was built and
                             * nothing standing shows it (2, 3), what the
                             * game puts there later (a pillar pushed on),
                             * flat, as the map draws it, also on ground
                             * that was relit or made up. */
                            px = up[3] && (sunk ||
                                           ((patch->bare[y] >> x & 1u) &&
                                            !(drawn[i] & 0x0cu)))
                                     ? up
                                 : (drawn[i] & 1u) && low[3] ? low
                                 /* A hole the game puts in the floor (one
                                  * that gives way) is see-through there:
                                  * the black behind the map. */
                                 : (drawn[i] & 1u) && was[3] && !up[3] &&
                                         patch->lower_word !=
                                             town->tile_lower[(size_t)ty *
                                                  town->tiles_wide +
                                              (size_t)tx + i]
                                     ? black
                                     : was;
                            break;
                        case 5: px = low[3] || low_gone ? low : was; break;
                        case 6: px = up[3] || up_gone ? up : was; break;
                        case 7:
                            px = up[3] ? up : low[3] ? low
                                 : low_gone && up_gone ? up : was;
                            break;
                        default: px = up[3] ? up : low[3] ? low : was; break;
                        }
                    }
                    static const uint8_t none[4] = {0, 0, 0, 0};
                    if (cut && (cut[y] >> x) & 1u)
                        px = none;
                    uint8_t *out = texels + (((size_t)(k - first) * 8u + y) *
                                                 wide + (size_t)i * 8u + x) * 4u;
                    const unsigned a = px[3];
                    out[0] = (uint8_t)((px[0] * a + 127u) / 255u);
                    out[1] = (uint8_t)((px[1] * a + 127u) / 255u);
                    out[2] = (uint8_t)((px[2] * a + 127u) / 255u);
                    out[3] = (uint8_t)a;
                }
        }
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, tx * 8, ty * 8, (GLint)first,
                    (GLsizei)wide, 8, (GLsizei)(last - first + 1u), GL_RGBA,
                    GL_UNSIGNED_BYTE, texels);
}

static void PutTownTile(const Lufia2Hd2dTown *town, int tx, int ty,
                        const Lufia2Hd2dTilePatch *patch) {
    PutTownTiles(town, tx, ty, 1, &patch);
}

/* The words a tile is known by from now on. What stands on it hides who is
 * behind it by itself: it is no wall drawn over them. */
static uint32_t TownShows(const Lufia2Hd2dTilePatch *patch) {
    const unsigned upper =
        patch->stands ? patch->upper_word & ~0x2000u : patch->upper_word;
    return ((uint32_t)patch->lower_word << 16) | upper;
}

/* Whether the game shows another tile here than the scene was built from. An
 * empty upper tile that only turned its priority bit looks the same: a bomb
 * that opens a wall does that to the row over the hole. */
static bool TownTileChanged(const Lufia2Hd2dTown *town, size_t t) {
    const uint32_t built =
        ((uint32_t)town->tile_lower[t] << 16) | town->tile_upper[t];
    const uint32_t other = s_gl.town_shown[t] ^ built;
    return other && !(other == 0x2000u && !(built & 0x03ffu));
}

/* A door that opened is drawn anew in the face it stands in; who walks in
 * stands behind that face, where the game draws them in the doorway. How
 * far in front of them that face is: the run of tiles drawn anew from
 * their feet down, of what stands (a wall, a house) and not of the ground,
 * ends where the face does. */
static float TownDoorLift(const Lufia2Hd2dTown *town, float map_x,
                          float map_row) {
    if (!s_gl.town_shown || !town->tile_lower || map_x < 0.0f ||
        map_row < 1.0f)
        return 0.0f;
    const int tx = (int)(map_x / 8.0f);
    const int ty = (int)((map_row - 1.0f) / 8.0f);
    if (tx >= (int)town->tiles_wide)
        return 0.0f;
    int y = ty;
    while (y < (int)town->tiles_high && !Lufia2Hd2dTownFloods(town, tx, y)) {
        const size_t t = (size_t)y * town->tiles_wide + (size_t)tx;
        if (!TownTileChanged(town, t) || !(town->tile_drawn[t] & 0x0eu))
            break;
        y++;
    }
    const float front = (float)y * 8.0f;
    /* Also with their feet on the very edge of it: half before it. */
    return y > ty ? front - map_row + 0.5f : 0.0f;
}

/* A shot, or what else is loose, in the middle of something small that
 * stands (an arrow that flies on over bushes): the game draws it over that,
 * unless the map says it covers sprites. How far in front of the thing's own
 * place the face of what stands in its cell is, 0 where nothing does. */
static float TownLooseLift(const Lufia2Hd2dTown *town, float west, float east,
                           float map_row) {
    if (!town->tile_lower || west < 0.0f || map_row < 1.0f)
        return 0.0f;
    const int ty = (int)((map_row - 1.0f) / 8.0f);
    const int x0 = (int)(west / 8.0f), x1 = (int)((east - 1.0f) / 8.0f);
    int front = -1;
    for (int y = ty; y <= (ty | 1) && y < (int)town->tiles_high; y++)
        for (int x = x0; x <= x1 && x < (int)town->tiles_wide; x++) {
            const size_t t = (size_t)y * town->tiles_wide + (size_t)x;
            if (!(town->tile_drawn[t] & 0x0eu))
                continue;
            if ((town->tile_lower[t] | town->tile_upper[t]) & 0x2000u)
                return 0.0f;
            front = y + 1;
        }
    return front < 0 ? 0.0f : (float)front * 8.0f - map_row + 0.5f;
}

/* The party in the face of a wall that is whole (it came through a passage
 * whose other end is still blocked: map 63 from 65): the game draws them
 * over it, unless the map says it covers sprites. How far in front of their
 * place the face is, 0 where none stands. Not at a bush or a low wall, with
 * nothing standing above their feet: behind those they are. */
static float TownWallLift(const Lufia2Hd2dTown *town, float map_x,
                          float map_row) {
    if (!town->tile_lower || map_x < 0.0f || map_row < 1.0f)
        return 0.0f;
    const int tx = (int)(map_x / 8.0f);
    const int ty = (int)((map_row - 1.0f) / 8.0f);
    int y = ty > 2 ? ty - 2 : 0;
    for (; tx < (int)town->tiles_wide && y < (int)town->tiles_high; y++) {
        const size_t t = (size_t)y * town->tiles_wide + (size_t)tx;
        if (!(town->tile_drawn[t] & 0x0eu))
            break;
        if ((town->tile_lower[t] | town->tile_upper[t]) & 0x2000u)
            return 0.0f;
    }
    /* No wall is that high: places side by side that things can be pushed to
     * (the hall of the organ, map 5B, 272 rows of them). Only past what may
     * stand right before them, not up to the camera. */
    enum { HIGHEST = 8 };
    if (y > ty + HIGHEST)
        y = (ty | 1) + 3;
    return y > ty ? (float)y * 8.0f - map_row + 0.5f : 0.0f;
}

/* Floor over a door, the edge of a pit it stands in: the game turned it to
 * be drawn over sprites as the door opened. */
static bool TownFloorCovers(const Lufia2Hd2dTown *town, size_t t) {
    const uint32_t shown = s_gl.town_shown[t];
    return !(town->tile_drawn[t] & 0x0eu) && TownTileChanged(town, t) &&
           (((shown >> 16 & 0x2000u) && (shown >> 16 & 0x03ffu)) ||
            ((shown & 0x2000u) && (shown & 0x03ffu)));
}

/* The row above which the map is drawn over whoever stands in a door that
 * opened (its lintel, the wall over it), or -1 where the game draws them
 * over the wall. `*past`: their feet are past the opening, behind the wall
 * over it, where the game shows nothing of them any more. */
static float TownLintel(const Lufia2Hd2dTown *town, float map_x,
                        float map_row, bool *past) {
    enum { UNDER = 6 };          /* tiles a wall may stand over a door */
    *past = false;
    if (!s_gl.town_shown || !town->tile_lower || map_x < 0.0f ||
        map_row < 1.0f)
        return -1.0f;
    const int tx = (int)(map_x / 8.0f);
    const int ty = (int)((map_row - 1.0f) / 8.0f);
    if (tx >= (int)town->tiles_wide || ty >= (int)town->tiles_high)
        return -1.0f;
    int y = ty, below = 0;
    bool opened = false;
    for (; y < (int)town->tiles_high && below <= UNDER; y++, below++) {
        const size_t t = (size_t)y * town->tiles_wide + (size_t)tx;
        if (Lufia2Hd2dTownFloods(town, tx, y))
            break;
        if (TownFloorCovers(town, t))
            continue;
        if (!(town->tile_drawn[t] & 0x0eu))
            break;
        if (TownTileChanged(town, t)) {
            opened = true;
            break;
        }
        /* Behind the wall only where the map covers a sprite. */
        if (!((town->tile_upper[t] | town->tile_lower[t]) & 0x2000u))
            break;
    }
    if (!opened)
        return -1.0f;
    if (below) {
        *past = true;
        return -1.0f;
    }
    while (y > 0) {
        const size_t t = (size_t)(y - 1) * town->tiles_wide + (size_t)tx;
        const bool edge = TownFloorCovers(town, t);
        if (!TownTileChanged(town, t) || edge) {
            /* The hole's own top tiles may cover a sprite too: rows of the
             * wall drawn anew with it, then the ragged edge of the hole,
             * most of it stone. */
            const int hole = y;
            float ragged = 0.0f;
            for (; y <= ty; y++) {
                const uint32_t top =
                    s_gl.town_shown[(size_t)y * town->tiles_wide + (size_t)tx];
                const uint8_t stone =
                    s_gl.town_touched[((size_t)town->tiles_high + y) *
                                          town->tiles_wide +
                                      (size_t)tx];
                /* Whole stone counts on either layer (map 5A has it on the
                 * upper one). */
                if (((top >> 16 & 0x2000u) && (top >> 16 & 0x03ffu)) ||
                    (stone >= 8u && (top & 0x2000u) && (top & 0x03ffu))) {
                    if (stone < 8u && !edge)
                        return (float)y * 8.0f + (float)stone;
                    ragged = 0.0f;
                    continue;
                }
                if (ragged > 0.0f || !(top & 0x2000u) || !(top & 0x03ffu))
                    break;
                ragged = 5.0f;
            }
            if (ragged > 0.0f)
                y--;
            if (y == hole && !(ragged > 0.0f) && !edge &&
                !((town->tile_upper[t] | town->tile_lower[t]) & 0x2000u))
                return -1.0f;
            return (float)y * 8.0f + ragged;
        }
        /* The ground behind changed too: a wall that opened from top to
         * bottom, nothing over it. */
        if (!(town->tile_drawn[t] & 0x0eu))
            return -1.0f;
        y--;
    }
    return -1.0f;
}

/* Whether a place of the map's picture lies in a channel that is full now:
 * there one stands on what floats on the water (a plank), level with the
 * floor, and not on the ground under it. */
static bool TownUnderWater(const Lufia2Hd2dTown *town, float map_x,
                           float row) {
    if (!s_gl.town_flooded)
        return false;
    for (unsigned i = 0; i < town->flood_count; i++) {
        const uint16_t *b = town->floods + (size_t)i * LUFIA2_HD2D_TOWN_FLOOD;
        if ((s_gl.town_flooded >> i & 1u) && map_x >= 8.0f * (float)b[0] &&
            map_x < 8.0f * (float)b[2] && row >= 8.0f * (float)b[1] &&
            row < 8.0f * (float)b[3])
            return true;
    }
    return false;
}

static bool TownBridge(const Lufia2Hd2dTown *town, const int16_t *box) {
    for (unsigned i = 0; i < town->bridge_count; i++)
        if (!memcmp(town->bridges + (size_t)i * 5u, box, 5u * sizeof *box))
            return true;
    return false;
}

/* Blocks of rock that slide off with who stands on one (map C7: four steps,
 * that move out over the lava and go down into it). The game draws each with
 * sprites, 48 wide: 32 rows of its top, 32 of its front. They stand in one
 * line, each as high above the ground as its top is drawn above that line,
 * and go straight down: so where the line is follows from how high the
 * first one stood as they set off. */
enum { RIDE_PARTS = 16, RIDE_WIDE = 48, RIDE_HIGH = 32 };
typedef struct RidePart {
    float x, row, high;     /* west edge, first row, height of the top */
    bool front;
} RidePart;
static struct {
    unsigned count, map_id;
    float line;             /* where their north edge is, in the world */
    uint32_t seen;
    bool on;
    RidePart part[RIDE_PARTS];
    uint8_t of[LUFIA2_HD2D_MAX_ACTORS];     /* an actor's part + 1 */
} s_ride;

static float TownStandLift(const Lufia2Hd2dTown *town, float map_x,
                           float map_row, bool low);

static bool RidePiece(const Lufia2Hd2dActor *actor, int wide) {
    return actor->kind == LUFIA2_HD2D_ACTOR_HERO && !actor->loose &&
           !actor->over && actor->x1 - actor->x0 == wide &&
           actor->y1 - actor->y0 == RIDE_HIGH;
}

static void TownRide(const Lufia2Hd2dTown *town, const Lufia2Hd2dScene *scene,
                     const Lufia2Hd2dGround *ground) {
    enum { LEAST = 6, STANDS = 16 };        /* parts; how high the first */
    const bool same = s_ride.map_id == town->map_id &&
                      scene->serial - s_ride.seen <= 4u;
    s_ride.count = 0;
    memset(s_ride.of, 0, sizeof s_ride.of);
    for (unsigned i = 0; i < scene->actor_count; i++) {
        const Lufia2Hd2dActor *west = &scene->actor[i];
        if (!RidePiece(west, 16) || s_ride.count == RIDE_PARTS)
            continue;
        for (unsigned j = 0; j < scene->actor_count; j++) {
            const Lufia2Hd2dActor *east = &scene->actor[j];
            if (!RidePiece(east, 32) || east->x0 != west->x1 ||
                east->y0 != west->y0 || s_ride.of[j])
                continue;
            RidePart *part = &s_ride.part[s_ride.count++];
            part->x = (float)(ground->map_x + west->x0);
            part->row = (float)(ground->map_y + west->y0);
            s_ride.of[i] = s_ride.of[j] = (uint8_t)s_ride.count;
            break;
        }
    }
    const unsigned count = s_ride.count;
    s_ride.count = 0;       /* till they are known, no floor of their own */
    if (count < LEAST) {
        memset(s_ride.of, 0, sizeof s_ride.of);
        return;
    }
    if (!same) {
        const RidePart *first = &s_ride.part[0];
        for (unsigned p = 1; p < count; p++)
            if (s_ride.part[p].row < first->row)
                first = &s_ride.part[p];
        const float high = TownStandLift(town, first->x + RIDE_WIDE * 0.5f,
                                         first->row + RIDE_HIGH * 0.5f, false);
        s_ride.on = high >= (float)STANDS;
        s_ride.line = floorf((first->row + high) / 8.0f + 0.5f) * 8.0f;
    }
    s_ride.map_id = town->map_id;
    s_ride.seen = scene->serial;
    if (!s_ride.on) {
        memset(s_ride.of, 0, sizeof s_ride.of);
        return;
    }
    for (unsigned p = 0; p < count; p++) {
        RidePart *part = &s_ride.part[p];
        part->front = false;
        for (unsigned q = 0; q < count; q++)
            part->front = part->front ||
                          (s_ride.part[q].x == part->x &&
                           s_ride.part[q].row == part->row - RIDE_HIGH);
        part->high = s_ride.line - part->row +
                     (part->front ? (float)RIDE_HIGH : 0.0f);
    }
    s_ride.count = count;
}

/* How high the floor is under feet that end on map row `map_row` (their
 * last row is the one above): the highest box of the scene's raised floors
 * (a podium) or sunk floors (a cave's pit, a negative height) that holds
 * them, 0 elsewhere. `low`: not on a bridge, but on what is under it. */
static float TownStandLift(const Lufia2Hd2dTown *town, float map_x,
                           float map_row, bool low) {
    float high = 0.0f;
    bool held = false;
    const float row = map_row - 1.0f;
    for (unsigned p = 0; p < s_ride.count; p++) {
        const RidePart *part = &s_ride.part[p];
        if (!part->front && s_ride.map_id == town->map_id &&
            map_x >= part->x && map_x < part->x + RIDE_WIDE &&
            row >= part->row && row < part->row + RIDE_HIGH)
            return part->high;
    }
    if (TownUnderWater(town, map_x, row))
        return 0.0f;
    for (unsigned i = 0; i < town->stand_count; i++) {
        const int16_t *box = town->stands + (size_t)i * 5u;
        if (map_x >= (float)box[0] && map_x < (float)box[1] &&
            row >= (float)box[2] && row < (float)box[3] &&
            (!held || (float)box[4] > high) &&
            !(low && TownBridge(town, box))) {
            high = (float)box[4];
            held = true;
        }
    }
    /* On the wall down into a pit (a ladder, drawn above the pit's floor in
     * the picture) one is as deep as one has climbed down it. */
    for (unsigned i = 0; !held && i < town->stand_count; i++) {
        const int16_t *box = town->stands + (size_t)i * 5u;
        const float top = (float)(box[2] + box[4]);
        if (box[4] < 0 && map_x >= (float)box[0] && map_x < (float)box[1] &&
            row >= top && row < (float)box[2] && top - row < high)
            high = top - row;
    }
    return high;
}

/* Whether the party is under the bridge it is at, not on it. */
static bool TownPartyLow(const Lufia2Hd2dScene *scene) {
    for (unsigned i = 0; i < scene->actor_count; i++)
        if (scene->actor[i].owner == 1 && !scene->actor[i].loose)
            return scene->actor[i].low;
    return false;
}

/* A bridge that breaks under who stands on it: they fall straight down from
 * it, and the game's picture of them goes down by as much as they fall. */
static void TownDrop(const Lufia2Hd2dTown *town, const Lufia2Hd2dActor *actor,
                     uint32_t serial, float map_x, float map_row,
                     float *stand) {
    enum { DEEP = 16 };
    static struct {
        float x, row, high;
        uint32_t seen;
        bool on, falls;
    } kept[256];
    if (!town->bridge_count || !actor->owner || actor->loose)
        return;
    const unsigned who = actor->owner;
    const bool same = serial - kept[who].seen <= 2u &&
                      fabsf(map_x - kept[who].x) < 4.0f &&
                      map_row >= kept[who].row - 1.0f;
    const bool falls = same && (kept[who].on || kept[who].falls) &&
                       kept[who].high - *stand > (float)DEEP;
    const float z = kept[who].row + kept[who].high;
    kept[who].seen = serial;
    if (falls && z - map_row > *stand) {
        kept[who].falls = true;
        *stand = z - map_row;
        return;
    }
    kept[who].falls = false;
    kept[who].x = map_x;
    kept[who].row = map_row;
    kept[who].high = *stand;
    kept[who].on =
        *stand > TownStandLift(town, map_x, map_row, true) + (float)DEEP;
}

/* The hook thrown aside: its chain and who it pulls go over what lies lower
 * between, and stay as high as where it was thrown from (map 65: from one
 * height to the next). That height while the party's body has a level chain
 * at its side, and `*row` the body's map row; 0 without one. */
static float TownHooked(const Lufia2Hd2dTown *town,
                        const Lufia2Hd2dScene *scene, float east, float south,
                        float *row) {
    enum { CHAIN_HIGH = 24, TOUCHES = 6, SAME_ROW = 2 };
    static uint32_t seen;
    static unsigned map_id;
    static float held, held_row;
    for (unsigned i = 0; i < scene->actor_count; i++) {
        const Lufia2Hd2dActor *body = &scene->actor[i];
        if (body->owner != 1 || body->loose)
            continue;
        for (unsigned j = 0; j < scene->actor_count; j++) {
            const Lufia2Hd2dActor *chain = &scene->actor[j];
            if (!chain->loose || chain->over || chain->lies ||
                chain->y1 - chain->y0 >= CHAIN_HIGH ||
                chain->x1 - chain->x0 <= chain->y1 - chain->y0 ||
                chain->y0 >= body->y1 || chain->y1 <= body->y0 + 4 ||
                chain->x0 - body->x1 > TOUCHES ||
                body->x0 - chain->x1 > TOUCHES)
                continue;
            *row = south + (float)body->foot;
            if (map_id != town->map_id || scene->serial - seen > 4u ||
                fabsf(*row - held_row) > (float)SAME_ROW) {
                map_id = town->map_id;
                held_row = *row;
                held = TownStandLift(
                    town, east + (float)(body->x0 + body->x1) * 0.5f, *row,
                    body->low);
            }
            seen = scene->serial;
            return fmaxf(held, 0.0f);
        }
    }
    return 0.0f;
}

/* The height of the floor at a place of the map itself, not of its picture:
 * a floor h high shows h rows further up. */
static float TownFloorAt(const Lufia2Hd2dTown *town, float map_x, float z) {
    float high = 0.0f;
    bool held = false;
    if (TownUnderWater(town, map_x, z - 1.0f))
        return 0.0f;
    for (unsigned i = 0; i < town->stand_count; i++) {
        const int16_t *box = town->stands + (size_t)i * 5u;
        const float row = z - (float)box[4] - 1.0f;
        if (map_x >= (float)box[0] && map_x < (float)box[1] &&
            row >= (float)box[2] && row < (float)box[3] &&
            (!held || (float)box[4] > high)) {
            high = (float)box[4];
            held = true;
        }
    }
    return high;
}

/* Someone who jumps: the game only moves their picture. In the map they go
 * one cell on, a pixel a picture, up a little on the way, and then down to
 * the floor there. So how high they are follows from where they are and the
 * picture row: over the ledge above it, and down only as they fall. `*floor`
 * and `*floor_z`: the ground under them, for their shadow. False when they
 * do not jump; every body is followed, so that a jump's start is known. */
static bool TownJump(const Lufia2Hd2dTown *town, const Lufia2Hd2dActor *actor,
                     uint32_t serial, float map_x, float map_row,
                     float *stand, float *floor, float *floor_z) {
    enum { CELL = 16 };
    static struct {
        float x, z, stand;      /* `stand`: the floor it leaves */
        uint32_t from;
        bool jumps, across, north;
    } kept[256];
    if (!actor->owner || actor->loose ||
        actor->kind == LUFIA2_HD2D_ACTOR_FLOATER)
        return false;
    const unsigned who = actor->owner;
    if (!actor->jumps) {
        kept[who].x = map_x;
        kept[who].z = map_row + *stand;
        kept[who].stand = *stand;
        kept[who].jumps = false;
        return false;
    }
    if (!kept[who].jumps) {
        /* First seen in the air: as if from here. */
        if (fabsf(kept[who].x - map_x) + fabsf(kept[who].z - *stand - map_row) >
            2.0f * CELL) {
            kept[who].x = map_x;
            kept[who].z = map_row + *stand;
            kept[who].stand = *stand;
        }
        kept[who].jumps = true;
        kept[who].from = serial - 1u;
        kept[who].across = kept[who].north = false;
    }
    if (fabsf(map_x - kept[who].x) > 3.0f)
        kept[who].across = true;
    float z = kept[who].z;
    if (!kept[who].across) {
        const float gone =
            fminf((float)(uint32_t)(serial - kept[who].from), (float)CELL);
        if (gone < 6.0f && map_row + kept[who].stand - z < -6.0f &&
            !(*stand < 0.0f))
            kept[who].north = true;
        z += kept[who].north ? -gone : gone;
    }
    *floor_z = z;
    *floor = TownFloorAt(town, map_x, z);
    *stand = fmaxf(z - map_row, *floor);
    return true;
}

/* Someone the game draws far above their place is falling into the room (a
 * hole in the floor above): it is the jump's animation, but over a place that
 * does not move. Their picture stays where it is on screen, over that place,
 * not on the wall behind it. Followed to the floor, by where they fall: high
 * up the game's actor is out of the list the sprites are matched with. */
static bool TownFalls(const Lufia2Hd2dTown *town, const Lufia2Hd2dActor *actor,
                      uint32_t serial, float map_x, float south,
                      float *stand, float *floor, float *floor_z) {
    enum { FALL = 40, GAP = 3 };        /* higher than any jump; pictures */
    static struct { float x, row; uint32_t seen; bool on; } fall;
    const float feet = south + (float)actor->foot;
    if (actor->loose || actor->kind == LUFIA2_HD2D_ACTOR_FLOATER)
        return false;
    const bool same = fall.on && serial - fall.seen <= GAP &&
                      fabsf(map_x - fall.x) < 4.0f && feet <= fall.row + 2.0f;
    if (actor->owner && actor->jumps && actor->place - actor->foot > FALL) {
        fall.x = map_x;
        fall.row = south + (float)actor->place;
        fall.on = true;
    } else if (!same || (actor->owner && !actor->jumps)) {
        if (same)
            fall.on = false;            /* down */
        return false;
    }
    fall.seen = serial;
    *floor = TownStandLift(town, map_x, fall.row, false);
    *floor_z = fall.row + *floor;
    *stand = fmaxf(*floor_z - feet, *floor);
    return true;
}

enum { TOWN_ROCK = 12 };       /* the black round the rooms, a top */

/* The triangles that can come between a place and the eye: near it, before
 * it, rising over `low`. */
static unsigned TownNear(const Lufia2Hd2dTown *town, const float from[3],
                         float low, unsigned *near, unsigned most) {
    enum { F = LUFIA2_HD2D_TOWN_FLOATS, ACROSS = 96, BEFORE = 192 };
    unsigned count = 0;
    for (unsigned i = 0; i + 3 <= town->surface_from && count < most; i += 3) {
        const float *a = town->v + (size_t)i * F, *b = a + F, *c = b + F;
        if (fabsf(a[0] - from[0]) > ACROSS || a[2] - from[2] > BEFORE ||
            (a[2] < from[2] && b[2] < from[2] && c[2] < from[2]) ||
            (a[1] <= low && b[1] <= low && c[1] <= low))
            continue;
        const int kind = (int)(a[9] + 0.5f) & 15;
        if (((int)(a[9] + 0.5f) & LUFIA2_HD2D_TOWN_WALK) || kind == 11 ||
            kind == LUFIA2_HD2D_TOWN_GROUND || kind == LUFIA2_HD2D_TOWN_SPRITE)
            continue;
        near[count++] = i;
    }
    return count;
}

/* What of the town a ray from `from` along `along` meets: 0 nothing,
 * bit 0 what stands there, bit 1 the black round the rooms; and only what rises over
 * `low`, of the triangles `near`. Faces turned away are not drawn; nor are
 * cut-out texels, tiles the game has changed (a wall slid open) and, but for
 * the black, the pictures of rooms not shown. */
static int TownInTheWay(const Lufia2Hd2dTown *town, const Lufia2Hd2dGround *ground,
                        const unsigned *near, unsigned count,
                        const float from[3], const float along[3], float low) {
    enum { F = LUFIA2_HD2D_TOWN_FLOATS };
    int met = 0;
    for (unsigned i = 0; i < count; i++) {
        const float *a = town->v + (size_t)near[i] * F, *b = a + F, *c = b + F;
        const int kind = (int)(a[9] + 0.5f) & 15;
        const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        const float e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1],
                            e1[2] * e2[0] - e1[0] * e2[2],
                            e1[0] * e2[1] - e1[1] * e2[0]};
        const float slope = n[0] * along[0] + n[1] * along[1] + n[2] * along[2];
        if (!(slope > 1e-4f))
            continue;
        const float s[3] = {a[0] - from[0], a[1] - from[1], a[2] - from[2]};
        const float t = (s[0] * n[0] + s[1] * n[1] + s[2] * n[2]) / slope;
        if (!(t > 0.02f))
            continue;
        const float p[3] = {from[0] + along[0] * t, from[1] + along[1] * t,
                            from[2] + along[2] * t};
        if (p[1] <= low)
            continue;
        const float q[3] = {p[0] - a[0], p[1] - a[1], p[2] - a[2]};
        const float nn = n[0] * n[0] + n[1] * n[1] + n[2] * n[2];
        const float u = ((q[1] * e2[2] - q[2] * e2[1]) * n[0] +
                         (q[2] * e2[0] - q[0] * e2[2]) * n[1] +
                         (q[0] * e2[1] - q[1] * e2[0]) * n[2]) / nn;
        const float w = ((e1[1] * q[2] - e1[2] * q[1]) * n[0] +
                         (e1[2] * q[0] - e1[0] * q[2]) * n[1] +
                         (e1[0] * q[1] - e1[1] * q[0]) * n[2]) / nn;
        if (u < 0.0f || w < 0.0f || u + w > 1.0f)
            continue;
        if (kind == TOWN_ROCK) {
            met |= 2;
            continue;
        }
        const int px = (int)(a[3] + u * (b[3] - a[3]) + w * (c[3] - a[3]));
        const int py = (int)(a[4] + u * (b[4] - a[4]) + w * (c[4] - a[4]));
        const unsigned layer = (unsigned)(a[5] + 0.5f);
        if (px < 0 || py < 0 || px >= (int)town->tex_w ||
            py >= (int)town->tex_h || layer >= town->textures ||
            town->texels[(((size_t)layer * town->tex_h + (size_t)py) *
                              town->tex_w + (size_t)px) * 4u + 3u] < 128u)
            continue;
        const unsigned tx = (unsigned)px / 8u, ty = (unsigned)py / 8u;
        if (s_gl.town_shown && town->tile_lower && tx < town->tiles_wide &&
            ty < town->tiles_high) {
            const size_t at = (size_t)ty * town->tiles_wide + tx;
            if (s_gl.town_shown[at] !=
                (((uint32_t)town->tile_lower[at] << 16) | town->tile_upper[at]))
                continue;
        }
        const int cx = (int)p[0] / 16, cy = (int)floorf((p[2] - p[1]) / 16.0f);
        if (s_gl.town_masked && ground->hidden && cx >= 0 && cy >= 0 &&
            cx < (int)ground->cells_wide && cy < (int)ground->cells_high &&
            ground->hidden[(size_t)cy * ground->cells_wide + (size_t)cx])
            continue;
        met |= 1;
    }
    return met;
}

/* How far the hole round the party is open, 0 to 1. Open where a wall or the
 * black hides it from this eye though the game's own picture would show it,
 * and always under the black (a hidden passage): there the user wants to see
 * where the party goes ("maak muur en zwart allemaal transparant als speler
 * achter de muur staat, zodat hij nog te zien is", 2026-12-30). What covers
 * the party in the game too -- a statue, the wall over a door -- still does:
 * in a door that opened the hole stays shut, however far up it they are. */
static float TownPartyHole(const Lufia2Hd2dTown *town, const Lufia2Hd2dScene *scene,
                           const Lufia2Hd2dGround *ground, const float eye[3],
                           const float feet[3], float low) {
    static float open;
    static uint32_t seen;
    static unsigned map_id;
    static float was[3];
    static bool hidden;
    const bool anew = map_id != town->map_id || scene->brightness < 0.5f ||
                      scene->serial - seen > 30u;
    if (anew || memcmp(was, feet, sizeof was)) {
        static const float game[3] = {0.0f, 1.0f, 1.0f};
        static unsigned near[32768];
        const unsigned most =
            TownNear(town, feet, low, near, sizeof near / sizeof near[0]);
        int count = 0;
        for (int k = 0; k < 6; k++) {
            const float at[3] = {feet[0] + (k & 1 ? 5.0f : -5.0f),
                                 feet[1] + 6.0f + (float)(k >> 1) * 9.0f,
                                 feet[2]};
            const float to[3] = {eye[0] - at[0], eye[1] - at[1], eye[2] - at[2]};
            if (!TownInTheWay(town, ground, near, most, at, to, low))
                continue;
            const int also = TownInTheWay(town, ground, near, most,
                                          at, game, low);
            if (!also || (also & 2))
                count++;
        }
        /* Its feet alone behind a high front wall: that stays shut. */
        hidden = count > 2;
        memcpy(was, feet, sizeof was);
    }
    bool past;
    const bool in_door =
        TownLintel(town, feet[0], feet[2] - feet[1], &past) >= 0.0f || past;
    /* Straight on from one room to the next, a few steps under the black
     * between them, the game shows nothing: it opens for who turns aside in
     * there, goes on or stays (user, 2026-12-30: "Maxim die deels door
     * plafond clipt"). */
    static float free_at[2];
    static uint32_t since;
    if (!hidden || anew) {
        free_at[0] = feet[0];
        free_at[1] = feet[2];
        since = scene->serial;
    }
    const bool passing = fabsf(feet[0] - free_at[0]) < 3.0f &&
                         fabsf(feet[2] - free_at[1]) < 64.0f &&
                         scene->serial - since < 60u;
    const uint32_t frames = scene->serial - seen;
    const float step = anew ? 1.0f : fminf((float)frames, 8.0f) / 8.0f;
    open += hidden && !in_door && !passing ? step : -step;
    open = fminf(fmaxf(open, 0.0f), 1.0f);
    seen = scene->serial;
    map_id = town->map_id;
    return open;
}

/* Whether what stands over a pit goes down into it: a body always; a loose
 * thing only when it was down there as the room came up (a small creature),
 * or climbed down. What appears over a pit later, or comes in over its edge
 * (an arrow shot across, a puff of dust), stays up. By the game's actor,
 * from picture to picture; all of it anew whenever the picture is dark, as
 * it is between two rooms. */
static bool TownSinks(const Lufia2Hd2dTown *town, const Lufia2Hd2dScene *scene,
                      const Lufia2Hd2dActor *actor, float stand) {
    static struct { bool seen, sinks; float stand; } kept[256];
    static unsigned map_id;
    static uint32_t cleared;
    const bool dark = scene->brightness < 0.99f;
    if (map_id != town->map_id || (dark && cleared != scene->serial)) {
        memset(kept, 0, sizeof kept);
        map_id = town->map_id;
        cleared = scene->serial;
    }
    if (!actor->loose && actor->kind != LUFIA2_HD2D_ACTOR_FLOATER)
        return true;
    /* What a body carries, or a piece of it, goes where the body goes. */
    for (unsigned i = 0; i < scene->actor_count; i++) {
        const Lufia2Hd2dActor *body = &scene->actor[i];
        if (!body->loose && body->kind != LUFIA2_HD2D_ACTOR_FLOATER &&
            actor->owner && body->owner == actor->owner &&
            abs(body->foot - actor->foot) <= 1)
            return true;
    }
    if (!actor->owner)
        return false;
    const unsigned who = actor->owner;
    if (!kept[who].seen)
        kept[who].sinks = dark || stand > -16.0f;
    else if (stand < 0.0f && !(kept[who].stand < 0.0f))
        kept[who].sinks = stand > -16.0f;
    kept[who].seen = true;
    kept[who].stand = stand;
    return kept[who].sinks;
}

/* A pillar one pushes (user, 2026-12-30: "B: vierkant plat bovenop"): its
 * drawing, 16 x 32, folded round a body, every drawn point on its own line
 * of sight from the game's eye: the dark square (rows 0-11) flat on top, the
 * head's front, a round shaft and a square foot. `at`: picture column of its
 * left edge, its foot in the world; `pic`: where column and row 0 are. */
enum { PILLAR_QUADS = 64, MAX_PILLARS = 16, PILLAR_SHAFT = 6,
       PILLAR_SIDES = 8 };

static float *PillarQuad(float *out, const float p[4][3], const float uv[4][2],
                         const float pic[2], const float clip[4],
                         float shade) {
    float a[4][4];
    for (int c = 0; c < 4; c++) {
        a[c][0] = pic[0] + uv[c][0];
        a[c][1] = pic[1] + uv[c][1];
        a[c][2] = shade;
        a[c][3] = 0.0f;
    }
    return PutQuad(out, p, a, clip);
}

static float *PutPillar(float *out, const float at[3], const float pic[2],
                        bool square) {
    static const float kDeep = 11.0f, kStone[2] = {13.5f, 10.5f};
    const float clip[4] = {pic[0] + 0.5f, pic[1] + 0.5f, pic[0] + 15.5f,
                           pic[1] + 31.5f};
    /* The foot and the head: a front, two sides, a top. */
    const float kBox[2][2] = {{0.0f, square ? 16.0f : 5.0f}, {16.0f, 21.0f}};
    for (int b = 0; b < 2; b++) {
        const float y0 = kBox[b][0], y1 = kBox[b][1];
        for (int f = 0; f < 4; f++) {
            float p[4][3], uv[4][2];
            for (int c = 0; c < 4; c++) {
                const float s = (float)(c & 1), t = (float)(c >> 1);
                const float y = f == 3 ? y1 : y1 + (y0 - y1) * t;
                float x, z;
                if (f == 0)
                    x = 16.0f * s, z = 0.0f;
                else if (f == 3)
                    x = 16.0f * s, z = -kDeep * (1.0f - t);
                else
                    x = f == 1 ? 0.0f : 16.0f, z = -kDeep * (1.0f - s);
                p[c][0] = at[0] + x;
                p[c][1] = at[1] + y;
                p[c][2] = at[2] + z;
                uv[c][0] = f == 0 || f == 3 ? x
                           : 2.5f + (square && b == 0 ? 3.0f : 11.0f) * s;
                uv[c][1] = f == 3 ? 32.0f + z - y : 32.0f - y;
                if (f == 3 && b == 0)
                    uv[c][0] = kStone[0], uv[c][1] = kStone[1];
            }
            out = PillarQuad(out, p, uv, pic, clip,
                             f == 1 || f == 2 ? 0.35f : 0.0f);
        }
    }
    if (square)
        return out;
    /* The shaft's front half: height, half its width, half its depth. */
    static const float kShaft[PILLAR_SHAFT][3] = {
        {16.0f, 6.0f, 4.0f}, {14.5f, 5.4f, 3.5f}, {10.0f, 5.4f, 3.5f},
        {8.0f, 6.2f, 4.3f},  {6.5f, 7.2f, 5.1f},  {5.0f, 7.4f, 5.3f}};
    for (int r = 0; r + 1 < PILLAR_SHAFT; r++)
        for (int k = 0; k < PILLAR_SIDES; k++) {
            float p[4][3], uv[4][2];
            const float middle =
                ((float)k + 0.5f) / PILLAR_SIDES * kTownPi - kTownPi * 0.5f;
            for (int c = 0; c < 4; c++) {
                const float *ring = kShaft[r + (c >> 1)];
                const float turn = (float)(k + (c & 1)) / PILLAR_SIDES *
                                       kTownPi - kTownPi * 0.5f;
                const float x = 8.0f + ring[1] * sinf(turn);
                const float z = -kDeep * 0.5f + ring[2] * cosf(turn);
                p[c][0] = at[0] + x;
                p[c][1] = at[1] + ring[0];
                p[c][2] = at[2] + z;
                uv[c][0] = fminf(fmaxf(x, 1.5f), 14.5f);
                uv[c][1] = 32.0f + z - ring[0];
            }
            out = PillarQuad(out, p, uv, pic, clip,
                             0.35f * (1.0f - cosf(middle)));
        }
    return out;
}

/* A stone statue (maps A4, A5; user, 2026-12-31: "Geef ze een 3D-vorm"):
 * a square foot, and on it a body that swells toward the viewer. As with the
 * pillar every point takes the texel that falls on it from the game's eye,
 * so from there it is the drawing. `head`: only its upper half shows, one
 * that stands right before it has the rest; `at` is then where that half
 * ends, a tile short of its foot. */
static float *PutStatue(float *out, const float at[3], const float pic[2],
                        bool head) {
    enum { RINGS = 8, ACROSS = 8 };
    static const float kDeep = 9.0f, kFoot = 10.0f;
    /* Row of the picture, half its width there, how far it swells. */
    static const float kBody[RINGS][3] = {
        {0.0f, 4.5f, 0.5f},  {2.0f, 6.5f, 2.2f},  {5.0f, 7.5f, 3.4f},
        {9.0f, 7.5f, 3.8f},  {13.0f, 7.5f, 3.8f}, {16.0f, 7.5f, 4.0f},
        {19.0f, 7.5f, 4.2f}, {22.0f, 7.5f, 4.4f}};
    const float clip[4] = {pic[0] + 0.5f, pic[1] + 0.5f, pic[0] + 15.5f,
                           pic[1] + (head ? 15.5f : 31.5f)};
    const float south = at[2] + (head ? 16.0f : 0.0f);
    for (int r = 0; r + 1 < RINGS && !(head && kBody[r][0] >= 16.0f); r++)
        for (int k = 0; k < ACROSS; k++) {
            float p[4][3], uv[4][2];
            for (int c = 0; c < 4; c++) {
                const float *ring = kBody[r + (c >> 1)];
                const float x = 2.0f * (float)(k + (c & 1));
                const float off = fminf(fabsf(x - 8.0f) / ring[1], 1.0f);
                const float z =
                    -kDeep * 0.5f + ring[2] * sqrtf(1.0f - off * off);
                p[c][0] = at[0] + x;
                p[c][1] = at[1] + 32.0f + z - ring[0];
                p[c][2] = south + z;
                uv[c][0] = x;
                uv[c][1] = ring[0];
            }
            const float aside = fabsf((float)k - 3.5f) / 3.5f;
            out = PillarQuad(out, p, uv, pic, clip, 0.22f * aside * aside);
        }
    /* The foot: a front, two sides, a top of its own stone. */
    for (int f = 0; f < 4 && !head; f++) {
        float p[4][3], uv[4][2];
        for (int c = 0; c < 4; c++) {
            const float s = (float)(c & 1), t = (float)(c >> 1);
            const float y = f == 3 ? kFoot - 0.5f : kFoot * (1.0f - t);
            float x, z;
            if (f == 0)
                x = 16.0f * s, z = 0.0f;
            else if (f == 3)
                x = 2.0f + 12.0f * s, z = -kDeep * (1.0f - t);
            else
                x = f == 1 ? 1.0f : 15.0f, z = -kDeep * (1.0f - s);
            p[c][0] = at[0] + x;
            p[c][1] = at[1] + y;
            p[c][2] = south + z;
            uv[c][0] = f == 0 ? x : f == 3 ? 4.5f : 4.5f + 3.0f * s;
            uv[c][1] = f == 3 ? 29.5f : 32.0f - y;
        }
        out = PillarQuad(out, p, uv, pic, clip, f ? 0.45f : 0.0f);
    }
    return out;
}

/* A quarter of a panel that slides with a chest on it (map C2; user,
 * 2026-12-31: "Ook tijdens het schuiven rechtop"): the panel flat, plain
 * where the chest is, and the chest with the round lid the builder gives
 * one (vormen.py, chest), so that nothing changes as the panel comes to
 * rest. `at`: the quarter's north-west corner in the world, `pic` in the
 * actors' picture. */
static float *PutChest(float *out, const float at[3], const float pic[2],
                       unsigned corner) {
    enum { FRONT = 8, ROUND = 15 };
    static const float kSide[ROUND][2] = {      /* height, before the foot */
        {0.0f, 0.0f},   {5.0f, 0.0f},   {5.4f, 0.8f},   {6.8f, 0.8f},
        {9.0f, 0.0f},   {11.0f, -1.4f}, {12.2f, -2.8f}, {12.6f, -3.4f},
        {12.3f, -5.4f}, {11.0f, -7.6f}, {9.0f, -9.2f},  {6.8f, -9.9f},
        {5.4f, -9.9f},  {5.0f, -9.4f},  {0.0f, -9.4f}};
    const float cx = corner & 1u ? 16.0f : 0.0f;
    const float cy = corner & 2u ? 16.0f : 0.0f;
    float p[4][3], uv[4][2];
    /* The panel: beside the chest, before or behind it, under it. */
    const float whole[4] = {pic[0] + 0.5f, pic[1] + 0.5f, pic[0] + 31.5f,
                            pic[1] + 31.5f};
    for (int part = 0; part < 3; part++) {
        const float x = part == 0 ? 16.0f - cx : cx;
        const float y = part == 0 ? 0.0f : part == 1 ? 16.0f - cy : cy;
        const float high = part == 0 ? 32.0f : 16.0f;
        for (int c = 0; c < 4; c++) {
            uv[c][0] = x + (c & 1 ? 16.0f : 0.0f);
            uv[c][1] = y + (c >> 1 ? high : 0.0f);
            p[c][0] = at[0] + uv[c][0];
            p[c][1] = at[1];
            p[c][2] = at[2] + uv[c][1];
            if (part == 2) {
                uv[c][0] = cx > 0.0f ? 15.5f : 16.5f;
                uv[c][1] = cy > 0.0f ? 15.5f : 16.5f;
            }
        }
        out = PillarQuad(out, p, uv, pic, whole, 0.0f);
    }
    const float own[2] = {pic[0] + cx, pic[1] + cy};
    const float clip[4] = {own[0] + 0.5f, own[1] + 0.5f, own[0] + 15.5f,
                           own[1] + 15.5f};
    const float west = at[0] + cx, foot = at[2] + cy + 16.0f;
    for (int k = 0; k + 1 < ROUND; k++)
        for (int c = 0; c < 4; c++) {
            const float *edge = kSide[k + 1 - (c >> 1)];
            const float x = c & 1 ? 16.0f : 0.0f;
            p[c][0] = west + x;
            p[c][1] = at[1] + edge[0];
            p[c][2] = foot + edge[1];
            uv[c][0] = x;
            uv[c][1] = k + 1 < FRONT
                           ? 16.0f + edge[1] - edge[0]
                           : 15.9f - fminf(15.8f, edge[0] * 16.0f / 12.6f);
            if (c == 3)
                out = PillarQuad(out, p, uv, own, clip, 0.0f);
        }
    for (int side = 0; side < 2; side++)
        for (int k = 0; k < ROUND; k++) {
            const float middle[2] = {5.2f, -4.5f};
            const float *edge[4] = {middle, kSide[k], kSide[(k + 1) % ROUND],
                                    kSide[(k + 1) % ROUND]};
            for (int c = 0; c < 4; c++) {
                p[c][0] = west + (side ? 16.0f : 0.0f);
                p[c][1] = at[1] + edge[c][0];
                p[c][2] = foot + edge[c][1];
                uv[c][0] = 2.5f + (edge[c][1] + 9.9f) / 10.7f * 11.0f;
                uv[c][1] = 15.9f - fminf(15.8f, edge[c][0] * 16.0f / 12.6f);
            }
            out = PillarQuad(out, p, uv, own, clip, 0.0f);
        }
    return out;
}

/* The map shows a tile otherwise than the town was built from: a door
 * opens, a chest, grass the game draws its own way. The town's pictures
 * follow, and go back to what was built once the map shows that again.
 * What the game animates without changing the map (fire, water: other
 * characters, colours turned round) is drawn anew as it changes; only the
 * layers that show the map as drawn take it, so what the builder made of a
 * tile stays, and a picture drawn from the frame the scene was built at is
 * what was built. Only the window the game draws is known; a tile outside
 * it keeps what it last showed. */
/* How high the flood quads lie: 0 level with the floor. */
static void PutWaterAt(const Lufia2Hd2dTown *town, float y) {
    if (s_gl.town_water_y == y)
        return;
    s_gl.town_water_y = y;
    const size_t stride = LUFIA2_HD2D_TOWN_FLOATS * sizeof(float);
    glBindBuffer(GL_ARRAY_BUFFER, s_gl.town_vbo);
    for (unsigned k = 0; k < town->flood_count * TOWN_FLOOD_VERTICES; k++)
        glBufferSubData(GL_ARRAY_BUFFER,
                        (GLintptr)((s_gl.town_flood_first + k) * stride +
                                   sizeof(float)),
                        sizeof y, &y);
}

/* Water a lever moves: its picture over the channels, and the quads as low
 * as it is. The rest of the pit is patched as any tile. Once it stands
 * still again, before the tiles are looked at, every tile of a
 * channel is drawn anew. */
static void EndMovingWater(const Lufia2Hd2dTown *town) {
    if (!s_gl.town_water_moves)
        return;
    s_gl.town_water_moves = false;
    PutWaterAt(town, 0.0f);
    for (unsigned i = 0; i < town->flood_count; i++) {
        const uint16_t *b = town->floods + (size_t)i * LUFIA2_HD2D_TOWN_FLOOD;
        for (unsigned y = b[1]; y < b[3]; y++)
            for (unsigned x = b[0]; x < b[2]; x++)
                s_gl.town_shown[(size_t)y * town->tiles_wide + x] = ~0u;
    }
}

static void MoveWater(const Lufia2Hd2dTown *town,
                      const Lufia2Hd2dGround *ground) {
    s_gl.town_water_moves = true;
    /* Just over the floor of the pit at its lowest. */
    PutWaterAt(town, 0.3f - (float)ground->water_low);
    const int x0 = (ground->origin_x + ground->map_x) / 8;
    const int y0 = (ground->origin_y + ground->map_y) / 8;
    glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)ground->tiles_wide * 8);
    for (unsigned i = 0; i < town->flood_count; i++) {
        const uint16_t *b = town->floods + (size_t)i * LUFIA2_HD2D_TOWN_FLOOD;
        const int xa = b[0] > x0 ? b[0] : x0, ya = b[1] > y0 ? b[1] : y0;
        const int xe = x0 + (int)ground->tiles_wide;
        const int ye = y0 + (int)ground->tiles_high;
        const int xb = b[2] < xe ? b[2] : xe, yb = b[3] < ye ? b[3] : ye;
        if (xa >= xb || ya >= yb)
            continue;
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, xa * 8, ya * 8, 4,
                        (xb - xa) * 8, (yb - ya) * 8, 1, GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        ground->water + ((size_t)(ya - y0) * 8u *
                                             ground->tiles_wide * 8u +
                                         (size_t)(xa - x0) * 8u) * 4u);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

/* The rows of a tile, from its top down, that hide a sprite behind them:
 * those its layers with priority fill but for a pixel. A hole blown in a
 * wall ends inside its tiles, open under a ragged edge of stone. */
static void TownEdge(const Lufia2Hd2dTown *town, size_t t,
                     const Lufia2Hd2dTilePatch *p) {
    int y = 0;
    for (; y < 8; y++) {
        int solid = 0;
        for (int x = 0; x < 8; x++) {
            const size_t at = (size_t)(y * 8 + x) * 4u + 3u;
            if (((p->lower_word & 0x2000u) && p->lower[at]) ||
                ((p->upper_word & 0x2000u) && p->upper[at]))
                solid++;
        }
        if (solid < 7)
            break;
    }
    s_gl.town_touched[(size_t)town->tiles_wide * town->tiles_high + t] =
        (uint8_t)y;
}

static void PatchTown(const Lufia2Hd2dTown *town,
                      const Lufia2Hd2dGround *ground, bool black) {
    if (!town->tile_lower || !s_gl.town_atlas)
        return;
    if (!ground->patches_known) {
        if (getenv("LUFIA2_HD2D_TOWN3D_TILES"))
            fprintf(stderr, "[town3d] more than %d tiles of the window "
                    "differ: none drawn anew\n", LUFIA2_HD2D_TILE_PATCHES);
        return;
    }
    const size_t tiles = (size_t)town->tiles_wide * town->tiles_high;
    if (!s_gl.town_shown) {
        s_gl.town_shown = (uint32_t *)malloc(tiles * sizeof(uint32_t));
        s_gl.town_asked = (uint32_t *)calloc(tiles, sizeof(uint32_t));
        s_gl.town_touched = (uint8_t *)calloc(tiles, 2);
        if (!s_gl.town_shown || !s_gl.town_asked || !s_gl.town_touched) {
            free(s_gl.town_shown);
            free(s_gl.town_asked);
            free(s_gl.town_touched);
            s_gl.town_shown = s_gl.town_asked = NULL;
            s_gl.town_touched = NULL;
            return;
        }
        for (size_t t = 0; t < tiles; t++)
            s_gl.town_shown[t] =
                ((uint32_t)town->tile_lower[t] << 16) | town->tile_upper[t];
        s_gl.town_patch_frame = 0;
    }
    const uint32_t frame = ++s_gl.town_patch_frame;
    if (!ground->water)
        EndMovingWater(town);
    /* In a town's first picture its depth maps, made as it was built, take
     * whatever the game shows otherwise. */
    const bool fresh = s_gl.town_fresh;
    s_gl.town_fresh = false;
    unsigned drawn = 0, changed = 0;
    /* Whatever the passes before left bound stays bound. */
    GLint was_bound = 0, was_unpack = 4, was_row = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &was_bound);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &was_unpack);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &was_row);
    glBindTexture(GL_TEXTURE_2D_ARRAY, s_gl.town_atlas);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    /* What the game animated (fire, water) is drawn anew though its words
     * are those the tile already shows, tiles side by side at once; the
     * rest only when their words change. */
    for (unsigned j = 0; j < ground->moved_count;) {
        const Lufia2Hd2dTilePatch *run[TOWN_RUN];
        const Lufia2Hd2dTilePatch *p = &ground->moved[j];
        unsigned n = 0;
        while (j < ground->moved_count && n < TOWN_RUN &&
               ground->moved[j].tile_y == p->tile_y &&
               ground->moved[j].tile_x == p->tile_x + (int)n) {
            const Lufia2Hd2dTilePatch *q = &ground->moved[j++];
            const size_t t =
                (size_t)q->tile_y * town->tiles_wide + (size_t)q->tile_x;
            s_gl.town_asked[t] = frame;
            s_gl.town_shown[t] = TownShows(q);
            TownEdge(town, t, q);
            if (fresh)
                TownStale(town, t);
            run[n++] = q;
        }
        PutTownTiles(town, p->tile_x, p->tile_y, n, run);
        drawn += n;
    }
    /* Stairs to another room of the same map: while the screen is black the
     * game's window is there half loaded. Drawn anew from that, the stone
     * that walls outside its view borrow stayed gone until the place itself
     * came into view. So much new at once waits for the light. */
    enum { HALF_LOADED = 160 };
    unsigned anew = 0;
    for (unsigned j = 0; j < ground->patch_count; j++) {
        const Lufia2Hd2dTilePatch *p = &ground->patches[j];
        anew += s_gl.town_shown[(size_t)p->tile_y * town->tiles_wide +
                                (size_t)p->tile_x] !=
                TownShows(p);
    }
    const bool hold = black && !fresh && anew > HALF_LOADED;
    for (unsigned j = 0; j < ground->patch_count; j++) {
        const Lufia2Hd2dTilePatch *p = &ground->patches[j];
        const size_t t =
            (size_t)p->tile_y * town->tiles_wide + (size_t)p->tile_x;
        const uint32_t now = TownShows(p);
        s_gl.town_asked[t] = frame;
        if (s_gl.town_shown[t] == now ? !p->animated : hold)
            continue;
        PutTownTile(town, p->tile_x, p->tile_y, p);
        TownEdge(town, t, p);
        if (s_gl.town_shown[t] != now)
            changed++;
        if (fresh || s_gl.town_shown[t] != now)
            TownStale(town, t);
        s_gl.town_shown[t] = now;
        drawn++;
    }
    const int x0 = (ground->origin_x + ground->map_x) / 8;
    const int y0 = (ground->origin_y + ground->map_y) / 8;
    for (unsigned wy = 0; wy < ground->tiles_high; wy++)
        for (unsigned wx = 0; wx < ground->tiles_wide; wx++) {
            const int x = x0 + (int)wx, y = y0 + (int)wy;
            if (x < 0 || y < 0 || x >= (int)town->tiles_wide ||
                y >= (int)town->tiles_high)
                continue;
            const size_t t = (size_t)y * town->tiles_wide + (size_t)x;
            const uint32_t built =
                ((uint32_t)town->tile_lower[t] << 16) | town->tile_upper[t];
            if (s_gl.town_asked[t] == frame || s_gl.town_shown[t] == built)
                continue;
            PutTownTile(town, x, y, NULL);
            TownStale(town, t);
            s_gl.town_shown[t] = built;
            drawn++;
            changed++;
        }
    /* A channel is full while the map shows its rock as water. */
    if (town->flood_count) {
        uint64_t full = 0;
        if (ground->water)
            MoveWater(town, ground);
        for (unsigned i = 0; !ground->water && i < town->flood_count; i++) {
            const uint16_t *b =
                town->floods + (size_t)i * LUFIA2_HD2D_TOWN_FLOOD;
            for (unsigned y = b[5]; y < b[7]; y++)
                for (unsigned x = b[4]; x < b[6]; x++) {
                    const size_t t = (size_t)y * town->tiles_wide + x;
                    if (s_gl.town_shown[t] !=
                        (((uint32_t)town->tile_lower[t] << 16) |
                         town->tile_upper[t]))
                        full |= (uint64_t)1 << i;
                }
        }
        if (full != s_gl.town_flooded) {
            s_gl.town_flooded = full;
            s_gl.town_maps_hold = false;
            changed++;
        }
    }
    /* What throws shadow and what stands seen from above follow a tile
     * whose words changed (a pillar pushed away and on, a bush cut): the
     * sun's map and a room's maps are made anew, else the pillar's shadow
     * stays where it stood and none falls where it went. */
    if (changed || (fresh && drawn)) {
        s_gl.town_sunny = false;
        s_gl.town_hide_generation = 0;
    }
    glBindTexture(GL_TEXTURE_2D_ARRAY, (GLuint)was_bound);
    glPixelStorei(GL_UNPACK_ALIGNMENT, was_unpack);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, was_row);
    if (drawn && getenv("LUFIA2_HD2D_TOWN3D_TILES"))
        fprintf(stderr,
                "[town3d] tiles drawn anew: %u (%u differ, %u animated)\n",
                drawn, ground->patch_count, ground->moved_count);
}

/* A balloon is one wide box with a small tail that points at who speaks,
 * under it or over it (the circles of a thought too). Where the tail ends
 * in the picture, and the box's columns and rows; false without a tail. */
typedef struct Balloon {
    bool box;                    /* there is a wide box at all */
    int x0, y0, x1, y1;
    float tip_x, tip_y;
} Balloon;

static bool FindBalloon(const Lufia2Hd2dScene *scene, Balloon *b) {
    enum { WIDE = 48, TAIL_WIDE = 28, TAIL_HIGH = 28, GAP = 2 };
    static int count[LUFIA2_HD2D_HEIGHT], first[LUFIA2_HD2D_HEIGHT],
        last[LUFIA2_HD2D_HEIGHT];
    const int width = (int)scene->width;
    const int height = scene->height < LUFIA2_HD2D_HEIGHT
                           ? (int)scene->height : LUFIA2_HD2D_HEIGHT;
    memset(b, 0, sizeof *b);
    int best = 0;
    for (int y = 0, run = 0; y < height; y++) {
        const uint8_t *row = scene->interface + (size_t)y * (size_t)width * 4u;
        count[y] = 0;
        first[y] = width;
        last[y] = -1;
        for (int x = 0; x < width; x++)
            if (row[x * 4 + 3]) {
                count[y]++;
                if (x < first[y]) first[y] = x;
                last[y] = x;
            }
        run = count[y] >= WIDE ? run + 1 : 0;
        if (run > best) {
            best = run;
            b->y0 = y - run + 1;
            b->y1 = y + 1;
        }
    }
    if (best < 8)
        return false;
    b->box = true;
    b->x0 = width;
    for (int y = b->y0; y < b->y1; y++) {
        if (first[y] < b->x0) b->x0 = first[y];
        if (last[y] >= b->x1) b->x1 = last[y] + 1;
    }
    /* Under the box, else over it: rows of a few pixels, to the last. */
    for (int down = 1; down >= -1; down -= 2) {
        int tip = -1, gap = 0;
        for (int k = 0; k < TAIL_HIGH; k++) {
            const int y = down > 0 ? b->y1 + k : b->y0 - 1 - k;
            if (y < 0 || y >= height)
                break;
            if (!count[y]) {
                if (++gap > GAP)
                    break;
                continue;
            }
            if (last[y] - first[y] >= TAIL_WIDE)
                break;
            gap = 0;
            tip = y;
        }
        if (tip < 0 || abs(tip - (down > 0 ? b->y1 : b->y0)) < 4)
            continue;
        b->tip_x = (float)(first[tip] + last[tip] + 1) * 0.5f;
        b->tip_y = (float)tip + 0.5f;
        return true;
    }
    return false;
}

/* The game writes a balloon where who speaks stands in its picture; seen by
 * this camera they stand elsewhere. So it moves along, to where the end of
 * its tail is beside them now, but never out of sight. While it opens and
 * closes it has no tail yet, and stays where it was last. */
static void MoveBalloon(const Lufia2Hd2dScene *scene,
                        const Lufia2Hd2dView *view,
                        const Lufia2Hd2dTown *town, const TownMat *mvp,
                        Finish *finish) {
    enum { REACH = 32, MARGIN = 1 };
    static struct { bool on; unsigned map_id; float dx, dy; } kept;
    const Lufia2Hd2dGround *ground = &scene->ground;
    Balloon b;
    const bool tail = FindBalloon(scene, &b);
    if (!b.box || kept.map_id != town->map_id) {
        kept.on = false;
        kept.map_id = town->map_id;
    }
    if (tail) {
        const Lufia2Hd2dActor *who = NULL;
        float best = (float)(REACH * REACH);
        for (unsigned i = 0; i < scene->actor_count; i++) {
            const Lufia2Hd2dActor *actor = &scene->actor[i];
            if (actor->kind == LUFIA2_HD2D_ACTOR_FLOATER)
                continue;
            const float dx = fmaxf(fmaxf((float)actor->x0 - b.tip_x,
                                         b.tip_x - (float)actor->x1), 0.0f);
            const float dy = fmaxf(fmaxf((float)actor->y0 - b.tip_y,
                                         b.tip_y - (float)actor->y1), 0.0f);
            if (dx * dx + dy * dy < best) {
                best = dx * dx + dy * dy;
                who = actor;
            }
        }
        if (who) {
            const float foot = (float)who->foot;
            const float middle =
                (float)ground->map_x + (float)(who->x0 + who->x1) * 0.5f;
            const float stand =
                TownStandLift(town, middle, (float)ground->map_y + foot,
                              who->low);
            const float p[3] = {
                (float)ground->map_x + b.tip_x,
                (foot - b.tip_y) * kTownUpright + stand,
                (float)ground->map_y + foot + stand};
            float ndc[3];
            TownProject(mvp, p, ndc);
            const float across =
                (float)scene->width / (float)view->content_width;
            const float x = ((ndc[0] * 0.5f + 0.5f) *
                                 (float)view->drawable_width -
                             (float)view->content_x) * across;
            const float y = (float)scene->height -
                            ((ndc[1] * 0.5f + 0.5f) *
                                 (float)view->drawable_height -
                             (float)view->content_y) *
                                (float)scene->height /
                                (float)view->content_height;
            kept.on = true;
            kept.dx = x - b.tip_x;
            kept.dy = y - b.tip_y;
        }
    }
    if (!kept.on)
        return;
    /* The whole target, in the picture's columns and rows. */
    const float sx = (float)scene->width / (float)view->content_width;
    const float sy = (float)scene->height / (float)view->content_height;
    const float left = -(float)view->content_x * sx;
    const float right = left + (float)view->drawable_width * sx;
    const float bottom =
        (float)scene->height + (float)view->content_y * sy;
    const float top = bottom - (float)view->drawable_height * sy;
    float dx = kept.dx, dy = kept.dy;
    dx = fminf(dx, fmaxf(right - MARGIN - (float)b.x1, 0.0f));
    dx = fmaxf(dx, fminf(left + MARGIN - (float)b.x0, 0.0f));
    dy = fminf(dy, fmaxf(bottom - MARGIN - (float)b.y1, 0.0f));
    dy = fmaxf(dy, fminf(top + MARGIN - (float)b.y0, 0.0f));
    /* Whole pixels of the target: the letters stay even. */
    finish->face_dx = floorf(dx / sx + 0.5f) * sx;
    finish->face_dy = floorf(dy / sy + 0.5f) * sy;
}

/* How high the camera looks: on a mountain, whose terraces lie hundreds of
 * pixels up, as high as the party stands, and it climbs along with it. On
 * other maps at the ground, 0: a pit or a podium there is no more than a
 * step. */
static float TownClimbed(const Lufia2Hd2dTown *town, const Lufia2Hd2dScene *scene,
                         const Lufia2Hd2dGround *ground) {
    enum { TOWN_CLIMBS = 96 };
    static float high;
    static uint32_t seen;
    static unsigned map_id;
    if (!ground->far) {
        /* Of rooms, only those that go up as high as a mountain does. */
        int most = 0;
        for (unsigned i = 0; i < town->stand_count; i++)
            if (town->stands[(size_t)i * 5u + 4u] > most)
                most = town->stands[(size_t)i * 5u + 4u];
        if (most < TOWN_CLIMBS)
            return 0.0f;
    }
    const float to =
        TownStandLift(town, (float)ground->party_x + 8.0f,
                      (float)ground->party_y + kTownPartyFeet,
                      TownPartyLow(scene));
    const uint32_t frames = scene->serial - seen;
    if (map_id != town->map_id || frames > 30u || scene->brightness < 0.05f)
        high = to;
    else if (frames)
        high += (to - high) * (1.0f - powf(0.88f, (float)frames));
    if (fabsf(to - high) < 0.05f)
        high = to;
    seen = scene->serial;
    map_id = town->map_id;
    return high;
}

/* The land far off (Lufia2Hd2dField's `far`) behind everything, where the
 * game's own picture has it. */
static void DrawFarView(const Lufia2Hd2dScene *scene,
                        const Lufia2Hd2dView *view,
                        const Lufia2Hd2dGround *ground, float lit, float blur) {
    const float wide = (float)(LUFIA2_HD2D_FAR_WIDE * 8);
    const float high = (float)(LUFIA2_HD2D_FAR_HIGH * 8);
    glActiveTexture(GL_TEXTURE0);
    if (!s_gl.far_texture) {
        glGenTextures(1, &s_gl.far_texture);
        glBindTexture(GL_TEXTURE_2D, s_gl.far_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_MIRRORED_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glBindTexture(GL_TEXTURE_2D, s_gl.far_texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, LUFIA2_HD2D_FAR_WIDE * 8,
                 LUFIA2_HD2D_FAR_HIGH * 8, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 ground->far);
    const float sx = (float)scene->width / (float)view->content_width;
    const float sy = (float)scene->height / (float)view->content_height;
    const float place[4] = {
        (float)view->drawable_width * sx, (float)view->drawable_height * sy,
        ground->far_x - (float)view->content_x * sx,
        ground->far_y - (float)(view->drawable_height - view->content_y -
                                view->content_height) * sy};
    const float finish[4] = {wide, high, lit, blur};
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDepthMask(GL_FALSE);
    glUseProgram(s_gl.town_far.id);
    Set1i(&s_gl.town_far, "u_source", 0);
    glUniform4fv(Uniform(&s_gl.town_far, "u_place"), 1, place);
    glUniform4fv(Uniform(&s_gl.town_far, "u_finish"), 1, finish);
    glUniform4fv(Uniform(&s_gl.town_far, "u_flash"), 1, ground->flash);
    glBindVertexArray(s_gl.empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glDepthMask(GL_TRUE);
}

static bool DrawTown(const Lufia2Hd2dScene *scene,
                     const Lufia2Hd2dView *view, Finish *finish,
                     const Lufia2Hd2dTown *town) {
    uint64_t since = PerfBegin();
    const bool built = EnsureTown(town);
    PerfEnd(LUFIA2_HD2D_PERF_TOWN, since);
    if (!built)
        return false;
    since = PerfBegin();
    PatchTown(town, &scene->ground, !(scene->brightness > 0.0f));
    PerfEnd(LUFIA2_HD2D_PERF_PATCH, since);
    {
        const char *tune = getenv("LUFIA2_HD2D_TOWN3D_CAMERA");
        if (tune)
            sscanf(tune, "%f,%f,%f,%f", &kTownPitch, &kTownFov, &kTownZoom,
                   &kTownUpright);
        tune = getenv("LUFIA2_HD2D_ROOM_LIGHT");
        if (tune)
            sscanf(tune, "%f,%f,%f,%f,%f,%f", &kRoomAmbient, &kRoomWindow,
                   &kRoomFire, &kRoomFireReach, &kRoomWindowGlow,
                   &kRoomWindowReach);
    }
    const Lufia2Hd2dGround *ground = &scene->ground;
    /* The rooms of a house: only the one the game shows, lit from its
     * windows and its fire, in nothing but the dark the game draws round
     * it. A town out of doors: the sun, land beyond, haze. */
    const bool room = ground->enclosed;
    since = PerfBegin();
    if (room)
        EnsureRoom(town, ground);
    else
        EnsureSun(town);
    PerfEnd(room ? LUFIA2_HD2D_PERF_ROOM : LUFIA2_HD2D_PERF_SUN, since);
    const bool masked = room && s_gl.town_masked;
    const float wide = (float)scene->width;
    const float aspect = (float)s_gl.width / (float)s_gl.height;
    const float lit = scene->brightness * scene->brightness;
    const char *look = getenv("LUFIA2_HD2D_TOWN3D_VIEW");
    const bool plain = look && !strcmp(look, "game");

    TownRide(town, scene, ground);
    /* Where the party stands: the picture's middle column, its row. */
    const float climbed = plain ? 0.0f : TownClimbed(town, scene, ground);
    const float focus_point[3] = {
        (float)ground->map_x + wide * 0.5f, climbed,
        (float)ground->map_y + kFieldPartyRow + climbed};
    TownMat mvp;
    float eye[3] = {0.0f, 0.0f, 0.0f};
    float dist;
    if (plain) {
        /* The game's projection onto the picture's place on the target:
         * map column x, map row z - y; nearer is a larger y + z. */
        const float ax = 2.0f * (float)view->content_width /
                         (wide * (float)view->drawable_width);
        const float bx = 2.0f * (float)view->content_x /
                         (float)view->drawable_width - 1.0f;
        const float ay = -2.0f * (float)view->content_height /
                         ((float)scene->height * (float)view->drawable_height);
        const float by = 2.0f * (float)(view->content_y +
                                        view->content_height) /
                         (float)view->drawable_height - 1.0f;
        const float x0 = (float)ground->map_x, y0 = (float)ground->map_y;
        const float range = 4096.0f;
        const float r[16] = {
            ax, 0.0f, 0.0f, bx - ax * x0,
            0.0f, -ay, ay, by - ay * y0,
            0.0f, -1.0f / range, -1.0f / range, 0.25f,
            0.0f, 0.0f, 0.0f, 1.0f};
        mvp = TownRows(r);
        eye[0] = focus_point[0];
        eye[1] = 4096.0f;
        eye[2] = focus_point[2] + 4096.0f;
        dist = 4096.0f;
    } else {
        /* Map pixels across the whole target where the party stands: the
         * picture's width fills the picture's place on it. */
        const float across = wide * (float)view->drawable_width /
                             (float)view->content_width;
        /* The outside of a tower is drawn straight from the front, where
         * all else is drawn from above: seen almost as the game draws it
         * (user, 2027-01-01), a long lens along the game's own line of
         * sight, with the picture's rows as high as they are drawn. */
        const bool front = ground->far_third;
        const float fov = (front ? 6.0f : kTownFov) * kTownPi / 180.0f;
        dist = across * 0.5f / (tanf(fov * 0.5f) * aspect) / kTownZoom;
        const float pitch = (front ? 45.0f : kTownPitch) * kTownPi / 180.0f;
        eye[0] = focus_point[0];
        eye[1] = focus_point[1] + sinf(pitch) * dist;
        eye[2] = focus_point[2] + cosf(pitch) * dist;
        mvp = TownMul(TownPerspective(fov, aspect,
                                      front ? dist * 0.5f : 4.0f,
                                      dist * (front ? 2.0f : 12.0f)),
                      TownLookAt(eye, focus_point));
        if (front)
            for (int c = 0; c < 4; c++)
                mvp.m[c * 4 + 1] *= sqrtf(2.0f);
    }
    /* The lens is sharpest just above the party's feet. */
    float focus[4];
    {
        const float chest[3] = {focus_point[0], climbed + 14.0f,
                                focus_point[2]};
        float ndc[3];
        TownProject(&mvp, chest, ndc);
        focus[0] = ndc[1] * 0.5f + 0.5f;
        focus[1] = 0.10f;
        focus[2] = 0.36f;
        /* The outside of a tower is seen from the side: all of it is as far
         * away, and sharp (user, 2027-01-01). */
        focus[3] = ground->far_third ? 0.0f
                                     : 0.0085f * (float)s_gl.height;
    }
    /* No distance to haze over in a room, and no sun to glow. */
    const float haze[4] = {dist * 0.95f, dist * 2.3f, room ? 0.0f : 0.55f,
                           room ? 0.0f : 0.10f};

    /* The sprites: each stands on its feet, a picture row a pixel of
     * height, so that seen as the game sees it it is its own picture.
     * For their shadows the same sprites turn round their feet to face the
     * sun, into the reflections' room, which a town does not use. */
    int actor_vertices, contact_vertices, pillar_vertices;
    enum { MAX_OVER = 16 };
    static float over[MAX_OVER * QUAD_VERTICES * QUAD_FLOATS];
    int over_vertices = 0;
    static float pillars[(MAX_PILLARS + 1) * PILLAR_QUADS * QUAD_VERTICES *
                         QUAD_FLOATS];
    bool sprites_cast = false;
    static float contacts[MAX_QUADS * QUAD_VERTICES * QUAD_FLOATS];
    {
        float *out = s_batches.actors, *cast = s_batches.reflections;
        float *pillar = pillars;
        unsigned pillar_count = 0;
        float *contact = contacts;
        const float east = (float)ground->map_x;
        const float south = (float)ground->map_y;
        const float *sun = s_gl.town_sun;
        float right[2] = {1.0f, 0.0f};
        const float flat = sqrtf(sun[0] * sun[0] + sun[2] * sun[2]);
        if (flat > 1e-4f)
            right[0] = sun[2] / flat, right[1] = -sun[0] / flat;
        float hook_row = 0.0f;
        const float hooked =
            plain ? 0.0f : TownHooked(town, scene, east, south, &hook_row);
        for (unsigned i = 0; i < scene->actor_count; i++) {
            const Lufia2Hd2dActor *actor = &scene->actor[i];
            const float x0 = (float)actor->x0, x1 = (float)actor->x1;
            const float y0 = (float)actor->y0, y1 = (float)actor->y1;
            /* Who rides such a block stands on it, on their own feet, and not
             * before the pieces of it that they are drawn over. */
            const float foot = s_ride.count && !actor->loose
                                   ? y1 : (float)actor->foot;
            /* Where its pixels are: in its place, or drawn apart. */
            const float dx = (float)actor->picture_dx;
            const float dy = (float)actor->picture_dy;
            const float columns[2] = {x0, x1}, rows[2] = {y0, y1};
            const float pivot = east + (x0 + x1) * 0.5f;
            float corner[4][3], turned[4][3], a[4][4];
            for (int c = 0; c < 4; c++) {
                const float column = columns[c & 1], row = rows[c >> 1];
                corner[c][0] = east + column;
                corner[c][1] = (foot - row) * (plain ? 1.0f : kTownUpright);
                corner[c][2] = south + foot;
                turned[c][0] = pivot + (corner[c][0] - pivot) * right[0];
                turned[c][1] = corner[c][1];
                turned[c][2] = corner[c][2] + (corner[c][0] - pivot) * right[1];
                a[c][0] = column + dx;
                a[c][1] = row + dy;
                a[c][2] = 0.0f;
                a[c][3] = 0.0f;
            }
            const float clip[4] = {x0 + dx + 0.5f, y0 + dy + 0.5f,
                                   x1 + dx - 0.5f, y1 + dy - 0.5f};
            if (s_ride.of[i] && !plain) {
                /* A block that slides: its top lies, its front and the two
                 * sides, of the same stone, stand under that. */
                const RidePart *part = &s_ride.part[s_ride.of[i] - 1u];
                const bool west = x1 - x0 < 24.0f;
                const float north = s_ride.line, side = west ? x0 : x1;
                for (int c = 0; c < 4; c++) {
                    corner[c][1] = part->high -
                                   (part->front && c >> 1 ? RIDE_HIGH : 0.0f);
                    corner[c][2] = north +
                                   (part->front || c >> 1 ? RIDE_HIGH : 0.0f);
                }
                out = PutQuad(out, corner, a, clip);
                cast = PutQuad(cast, corner, a, clip);
                for (int k = 0; part->front && k < (west ? 2 : 1); k++) {
                    const float pic[2] = {x0 + dx, y0 + dy};
                    float p[4][3], uv[4][2];
                    for (int c = 0; c < 4; c++) {
                        const float along = (c & 1) ? x1 - x0 : 0.0f;
                        p[c][0] = east + side;
                        p[c][1] = part->high - (c >> 1 ? RIDE_HIGH : 0.0f);
                        p[c][2] = north + (float)k * 16.0f + along;
                        uv[c][0] = along;
                        uv[c][1] = c >> 1 ? (float)RIDE_HIGH : 0.0f;
                    }
                    if (pillar + QUAD_VERTICES * QUAD_FLOATS <=
                        pillars + sizeof pillars / sizeof *pillars)
                        pillar = PillarQuad(pillar, p, uv, pic, clip, 0.35f);
                }
                continue;
            }
            float stand = 0.0f, floor_y = 0.0f, floor_z = 0.0f;
            const bool aloft =
                !plain && !actor->falls &&
                TownFalls(town, actor, scene->serial, pivot, south,
                                    &stand, &floor_y, &floor_z);
            /* A slab goes along the floor, and lies in it. */
            if (actor->lies && !plain) {
                /* A chain thrown over a pit stays up at its edges. */
                const float high =
                    actor->falls ? -(float)actor->fallen
                    : y1 - y0 < 24.0f
                        ? TownStandLift(town, pivot, south + y1, false)
                        : fmaxf(fmaxf(TownStandLift(town, pivot, south + y0,
                                                    false),
                                      TownStandLift(town, pivot, south + y1,
                                                    false)),
                                0.0f);
                if (actor->chest && !actor->falls &&
                    pillar_count < MAX_PILLARS) {
                    const float at[3] = {east + x0, high + 0.2f,
                                         south + y0 + high};
                    const float pic[2] = {x0 + dx, y0 + dy};
                    pillar = PutChest(pillar, at, pic, actor->chest - 1u);
                    pillar_count++;
                    continue;
                }
                for (int c = 0; c < 4; c++) {
                    corner[c][1] = high + 0.2f;
                    corner[c][2] = south + rows[c >> 1] + high;
                }
                out = PutQuad(out, corner, a, clip);
                continue;
            }
            if (actor->over && !plain) {
                for (int c = 0; c < 4; c++) {
                    corner[c][1] += climbed;
                    corner[c][2] += climbed;
                }
                if (over_vertices + 6 <= MAX_OVER * QUAD_VERTICES) {
                    PutQuad(over + over_vertices * QUAD_FLOATS, corner, a,
                            clip);
                    over_vertices += QUAD_VERTICES;
                }
                continue;
            }
            /* Past a door, behind the wall over it: nothing of it shows. */
            bool past = false;
            const float lintel =
                plain || aloft || actor->falls ? -1.0f
                      : TownLintel(town, pivot, south + foot, &past);
            if (!plain && past)
                continue;
            /* On a raised floor (a podium) it stands on it, and its shadow
             * with it: moved h up and h back, along the game's line of
             * sight, so the game's view of it does not change. In a sunk
             * floor (a pit) it stands down there, as much smaller as it is
             * farther away; what flies over it stays up, only its shadow
             * goes down. */
            if (!aloft) {
                stand = TownStandLift(town, pivot, south + foot, actor->low);
                TownDrop(town, actor, scene->serial, pivot, south + foot,
                         &stand);
                /* In a door, on the floor before it: the wall over a pit is
                 * no ladder there. */
                if (lintel >= 0.0f && stand < 0.0f)
                    stand = TownStandLift(
                        town, pivot,
                        south + foot +
                            TownDoorLift(town, pivot, south + foot) + 1.0f,
                        actor->low);
                if (actor->falls && !plain)
                    stand = -(float)actor->fallen + 0.2f;
                floor_y = stand;
                floor_z = south + foot + stand;
                if (hooked > stand && fabsf(south + foot - hook_row) <= 3.0f &&
                    (actor->owner == 1 || actor->loose))
                    stand = hooked;
            }
            if (!plain && !aloft && !actor->falls)
                TownJump(town, actor, scene->serial, pivot, south + foot,
                         &stand, &floor_y, &floor_z);
            const bool sinks =
                actor->falls || TownSinks(town, scene, actor, stand);
            const float raised = stand >= 0.0f || sinks ? stand : 0.0f;
            for (int c = 0; c < 4; c++) {
                corner[c][1] += raised;
                corner[c][2] += raised;
                turned[c][1] += stand;
                turned[c][2] += stand;
            }
            if (!plain) {
                const float feet[3] = {pivot, raised, south + foot + raised};
                TownKeepUpright(&mvp, eye, feet, corner);
            }
            /* In a door that opened it stands in front of the door, as the
             * game draws it. Moved along the game's line of sight it would
             * climb the door's face as it walks in, seen by this camera;
             * so it comes nearer along this camera's own rays, scaled about
             * the eye: the same picture, only in front. Its shadow stays. */
            float ahead = aloft || actor->falls
                              ? 0.0f
                              : TownDoorLift(town, pivot, south + foot);
            /* The face stands on the floor before it, raised like it. */
            if (ahead > 0.0f)
                ahead += fmaxf(TownStandLift(town, pivot,
                                             south + foot + ahead + 4.0f,
                                             actor->low),
                               0.0f);
            ahead -= fmaxf(raised, 0.0f);
            if (room && actor->owner == 1 && !actor->loose && !plain &&
                !aloft && stand == 0.0f && !(ahead > 0.5f))
                ahead = fmaxf(ahead, TownWallLift(town, pivot, south + foot));
            if (actor->loose && !(stand > 0.0f))
                ahead = fmaxf(ahead, TownLooseLift(town, east + x0, east + x1,
                                                   south + foot));
            /* Where a wall's face brings the party forward (also a place a
             * block can be pushed to: map 4F), what they hold comes along:
             * a bomb before them was behind their back. */
            if (room && actor->loose && !plain && !aloft && stand == 0.0f)
                for (unsigned h = 0; h < scene->actor_count; h++) {
                    const Lufia2Hd2dActor *by = &scene->actor[h];
                    if (by->owner != 1 || by->loose ||
                        abs(by->foot - actor->foot) > 3 ||
                        abs(by->x0 + by->x1 - actor->x0 - actor->x1) > 16)
                        continue;
                    const float row = south + foot +
                                      (float)(by->foot - actor->foot);
                    const float face = TownWallLift(town, pivot, row);
                    if (face > 0.0f)
                        ahead = fmaxf(ahead, row + face + 1.0f -
                                                 (south + foot));
                }
            /* Both come out on the door's face: the carried thing before its
             * carrier there too. */
            if (ahead > 0.0f && actor->loose &&
                actor->foot > actor->y1 + 3)
                ahead += 1.0f;
            if (ahead > 0.0f) {
                const float feet = south + foot + raised;
                const float k = (eye[2] - feet - ahead) / (eye[2] - feet);
                if (plain || !(k > 0.0f))
                    for (int c = 0; c < 4; c++) {
                        corner[c][1] += ahead;
                        corner[c][2] += ahead;
                    }
                else
                    for (int c = 0; c < 4; c++)
                        for (int j = 0; j < 3; j++)
                            corner[c][j] =
                                eye[j] + k * (corner[c][j] - eye[j]);
                /* The wall over the opening hides what is above it. */
                const float front = south + foot + raised + ahead - 0.5f;
                if (lintel >= 0.0f) {
                    const float most = front - lintel;
                    const float low = corner[2][1], tall = corner[0][1] - low;
                    /* This camera looks down less steeply than the game's rows
                     * are, so the last rows under the wall stayed in sight a
                     * little too long: legs at the top of an open door, of
                     * someone standing still behind it. As the game's own
                     * rows under it run out, so do these. */
                    const float left = south + y1 - lintel;
                    const float shown =
                        fminf((most - low) / tall,
                              (left - 2.0f) * 2.0f / fmaxf(y1 - y0, 1.0f));
                    if (!(shown > 0.0f))
                        continue;
                    if (shown < 1.0f)
                        for (int c = 0; c < 2; c++) {
                            corner[c][1] = most;
                            a[c][1] = a[c + 2][1] +
                                      shown * (a[c][1] - a[c + 2][1]);
                        }
                    /* Right under the wall, and not stretched. */
                    if (shown < 1.0f)
                        for (int c = 2; c < 4; c++)
                            corner[c][1] = fmaxf(low, most - shown * tall);
                }
            }
            if (actor->pillar && pillar_count < MAX_PILLARS) {
                const float at[3] = {pivot - 8.0f, raised,
                                     south + foot + raised};
                const float pic[2] = {(x0 + x1) * 0.5f - 8.0f + dx,
                                      y1 - (actor->pillar == 4 ? 16.0f
                                                               : 32.0f) + dy};
                pillar = actor->pillar >= 3
                             ? PutStatue(pillar, at, pic, actor->pillar == 4)
                             : PutPillar(pillar, at, pic, actor->pillar == 2);
                pillar_count++;
                /* Lower than its picture is. */
                for (int c = 0; c < 4; c++)
                    turned[c][1] = stand + (turned[c][1] - stand) *
                                   (actor->pillar >= 3 ? 0.85f : 0.66f);
            } else {
                out = PutQuad(out, corner, a, clip);
            }
            cast = PutQuad(cast, turned, a, clip);
            /* An ellipse on the ground round the feet, about the size of
             * the one the artist drew under them (which is taken out), lifted
             * a hair off the floor. */
            const float rx = (x1 - x0) * 0.5f, rz = rx * 0.55f;
            float flat[4][3], e[4][4];
            const float dark[4] = {0.5f, 0.0f, 0.0f, 0.0f};
            for (int c = 0; c < 4; c++) {
                const float u = (c & 1) ? 1.0f : -1.0f;
                const float w = (c >> 1) ? 1.0f : -1.0f;
                flat[c][0] = pivot + u * rx;
                flat[c][1] = floor_y + 0.05f;
                flat[c][2] = floor_z + w * rz;
                e[c][0] = u;
                e[c][1] = w;
                e[c][2] = e[c][3] = 0.0f;
            }
            contact = PutQuad(contact, flat, e, dark);
        }
        actor_vertices = (int)((out - s_batches.actors) / QUAD_FLOATS);
        pillar_vertices = (int)((pillar - pillars) / QUAD_FLOATS);
        contact_vertices = (int)((contact - contacts) / QUAD_FLOATS);
        if (!plain && (!room || s_gl.town_key))
            sprites_cast = TownCastShadows(
                scene, (int)((cast - s_batches.reflections) / QUAD_FLOATS));
    }

    glBindFramebuffer(GL_FRAMEBUFFER, s_gl.scene_back.framebuffer);
    glViewport(0, 0, s_gl.width, s_gl.height);
    float dark[3] = {0.0f, 0.0f, 0.0f};
    const float *flash = ground->flash;
    if (room) {
        /* What the game draws where no room is shown. */
        for (int k = 0; k < 3; k++) {
            const float c = fmaxf(fminf((float)ground->backdrop[k] / 255.0f *
                                            flash[0] + flash[1 + k], 1.0f),
                                  0.0f);
            dark[k] = c * c * lit;
        }
        glClearColor(dark[0], dark[1], dark[2], focus[3]);
    } else {
        glClearColor(0.30f * lit, 0.43f * lit, 0.66f * lit, focus[3]);
    }
    glClearDepth(1.0);
    glDepthMask(GL_TRUE);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (ground->far)
        DrawFarView(scene, view, ground, lit, plain ? 0.0f : 0.4f * focus[3]);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glFrontFace(GL_CCW);
    glDisable(GL_BLEND);

    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D_ARRAY, s_gl.town_atlas);
    /* A shadow sampler always has a depth map to look at, used or not. */
    const GLuint sun_map =
        room ? (s_gl.town_key ? s_gl.town_key : NoShadow())
             : (s_gl.town_sunny ? s_gl.town_shadow : NoShadow());
    Bind(6, sun_map);
    Bind(7, s_gl.town_height);
    Bind(4, s_gl.town_cast_map ? s_gl.town_cast_map : sun_map);
    TakeVeil(ground);

    glUseProgram(s_gl.town.id);
    SetTownLight(&s_gl.town, &mvp, eye, haze, focus, lit, plain,
                 sprites_cast);
    SetRoomLight(&s_gl.town, room, view->time);
    SetHide(&s_gl.town, masked);
    Set1i(&s_gl.town, "u_atlas", 5);
    Set2f(&s_gl.town, "u_texsize", (float)town->tex_w, (float)town->tex_h);
    Set1f(&s_gl.town, "u_time", (float)view->time);
    glUniform3f(Uniform(&s_gl.town, "u_right"), 1.0f, 0.0f, 0.0f);
    /* Furniture the party walks over (a stool) is left for later. */
    const bool walk_pass = s_gl.town_has_walk && !plain;
    Set1f(&s_gl.town, "u_walk_pass", walk_pass ? 1.0f : 0.0f);
    Set2f(&s_gl.town, "u_behind", (float)ground->party_y + kTownPartyFeet,
          room && !plain ? 1.0f : 0.0f);
    Set3f(&s_gl.town, "u_backdrop", dark);
    glUniform4fv(Uniform(&s_gl.town, "u_flash"), 1, flash);
    {
        const float x = (float)ground->party_x + 8.0f;
        const float row = (float)ground->party_y + kTownPartyFeet;
        const float high = TownStandLift(town, x, row, TownPartyLow(scene));
        const float feet[3] = {x, high, row + high};
        const float low = fmaxf(high, 0.0f) + 8.0f;
        const float open = room && !plain
                               ? TownPartyHole(town, scene, ground, eye, feet, low)
                               : 0.0f;
        glUniform4f(Uniform(&s_gl.town, "u_party"), x, high + 14.0f,
                    row + high, open);
        Set3f(&s_gl.town, "u_party_hole",
              (const float[3]){kTownHoleSharp, kTownHoleFaded, low});
        Set3f(&s_gl.town, "u_party_eye", eye);
    }
    {
        /* The front rim this much nearer the eye where the party stands:
         * enough for a sprite on it (its feet up to 8 px before it). */
        const float party[3] = {(float)ground->party_x + 8.0f, 14.0f,
                                (float)ground->party_y + kTownPartyFeet};
        const float dx = party[0] - eye[0], dy = party[1] - eye[1],
                    dz = party[2] - eye[2];
        const float far = sqrtf(dx * dx + dy * dy + dz * dz);
        const float keep = room && !plain && far > 4.0f * kTownRimPull
                               ? 1.0f - kTownRimPull / far
                               : 1.0f;
        glUniform4f(Uniform(&s_gl.town, "u_rim_pull"), plain ? 0.0f : eye[0],
                    plain ? 0.0f : eye[1], plain ? 0.0f : eye[2], keep);
    }
    glBindVertexArray(s_gl.town_vao);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)s_gl.town_surface_from);
    DrawFloods(town);
    DrawMovingWater(town);
    if (!plain && !ground->far && (!room || ground->veil))
        glDrawArrays(GL_TRIANGLES, (GLint)s_gl.town_vertices,
                     TOWN_FAR_VERTICES);

    /* The shade under their feet, over the town's floor. */
    if (contact_vertices && !plain) {
        glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ZERO, GL_SRC_COLOR, GL_ZERO, GL_ONE);
        glDepthMask(GL_FALSE);
        glUseProgram(s_gl.town_contact.id);
        SetMat(&s_gl.town_contact, "u_mvp", &mvp);
        DrawBatch(&s_gl.town_contact, contacts, contact_vertices);
        glDepthMask(GL_TRUE);
        glDisable(GL_BLEND);
    }

    /* Furniture walked over: hidden by what stands before it, but leaving
     * no depth, so that a sprite on it, or over it, stays whole, as in the
     * game, which draws the party over a stool. */
    if (walk_pass) {
        glEnable(GL_CULL_FACE);
        glDepthMask(GL_FALSE);
        glUseProgram(s_gl.town.id);
        Set1f(&s_gl.town, "u_walk_pass", 2.0f);
        glBindVertexArray(s_gl.town_vao);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)s_gl.town_surface_from);
        Set1f(&s_gl.town, "u_walk_pass", 0.0f);
        glDepthMask(GL_TRUE);
    }

    /* The sprites, drawn after the town. */
    if (actor_vertices || pillar_vertices || over_vertices) {
        glDisable(GL_CULL_FACE);
        glUseProgram(s_gl.town_actor.id);
        Set4f(&s_gl.town_actor, "u_flash", 1.0f, 0.0f, 0.0f, 0.0f);
        SetTownLight(&s_gl.town_actor, &mvp, eye, haze, focus, lit, plain,
                     false);
        if (ground->sprites_dry)   /* the game draws them over the water */
            Set4f(&s_gl.town_actor, "u_veil_box", 0.0f, 0.0f, 0.0f, 0.0f);
        SetRoomLight(&s_gl.town_actor, room, view->time);
        Bind(0, s_gl.texture[1]);
        Set1i(&s_gl.town_actor, "u_actors", 0);
        SetCast(&s_gl.town_actor, scene);
        DrawBatch(&s_gl.town_actor, s_batches.actors, actor_vertices);
        if (over_vertices) {
            /* Of the menu, not of the map: no shade of a wall on them. */
            glDisable(GL_DEPTH_TEST);
            Set1f(&s_gl.town_actor, "u_plain", 1.0f);
            DrawBatch(&s_gl.town_actor, over, over_vertices);
            Set1f(&s_gl.town_actor, "u_plain", plain ? 1.0f : 0.0f);
            glEnable(GL_DEPTH_TEST);
        }
        DrawBatch(&s_gl.town_actor, pillars, pillar_vertices);
    }

    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    glBindVertexArray(0);

    FocusPass();
    /* In a room, dust drifts only where there is light for it. */
    finish->air = !room ? &kAirTown3D
                  : !s_gl.cave ? &kAirRoom
                  : s_gl.lava_box[2] > 0.0f ? &kAirCaveLava : &kAirCaveRoom;
    finish->centre_x = (float)scene->native_x + 128.0f;
    finish->dust_where_lit = room;
    if (!plain)
        MoveBalloon(scene, view, town, &mvp, finish);
    return true;
}

/* A town or a dungeon: the map as the game shows it, lit; what marks it;
 * then the sprites in focus. */
static bool DrawField(const Lufia2Hd2dScene *scene,
                      const Lufia2Hd2dView *view, Finish *finish) {
    const Lufia2Hd2dGround *ground = &scene->ground;
    if (!ground->lower || !ground->upper || !ground->relief ||
        !ground->tiles_wide || !ground->tiles_high)
        return false;
    /* A town that has been built in 3D is shown as such, and so are the
     * rooms of its houses. */
    {
        const Lufia2Hd2dTown *town = Lufia2Hd2dTownFor(ground->map_id);
        if (town && DrawTown(scene, view, finish, town))
            return true;
    }
    UploadGround(ground);
    if (ground->cards && ground->soil)
        return DrawStage(scene, view, finish);
    /* A picture column and row are a point of the ground, and a row above
     * the feet is a row of height: the game's own view. */
    const WorldStage stage = {.upright = 1.0f};
    BuildWorldBatches(scene, &stage, (float)scene->native_x, 0.0f,
                      &s_batches);

    const Hd2dAir *air = ground->enclosed ? &kAirRoom : &kAirTown;
    const float per_row =
        (float)view->content_height / (float)scene->height;
    const float lit = scene->brightness * scene->brightness;
    const float centre_x = (float)scene->native_x + 128.0f;
    finish->air = air;
    finish->centre_x = centre_x;
    finish->dust_where_lit = ground->enclosed;

    glDisable(GL_BLEND);
    glUseProgram(s_gl.field.id);
    SetField(&s_gl.field, scene, view);
    Set4f(&s_gl.field, "u_focus", 0.011f * per_row, 62.0f, 0.62f * per_row,
          lit);
    Set4f(&s_gl.field, "u_haze", air->fog[0], air->fog[1], air->fog[2],
          air->fog_amount);
    Set4f(&s_gl.field, "u_centre", centre_x, kFieldPartyRow,
          (float)ground->map_x, (float)ground->map_y);
    if (ground->enclosed)
        Set4f(&s_gl.field, "u_light", 1.0f, 0.34f, 0.92f, 120.0f);
    else
        Set4f(&s_gl.field, "u_light", 0.0f, 0.10f, 0.98f, 0.0f);
    glUniform3f(Uniform(&s_gl.field, "u_backdrop"),
                (float)ground->backdrop[0] / 255.0f,
                (float)ground->backdrop[1] / 255.0f,
                (float)ground->backdrop[2] / 255.0f);
    Fullscreen(&s_gl.scene_back);

    FocusPass();

    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
                        GL_ONE_MINUS_SRC_ALPHA);
    Bind(0, s_gl.texture[1]);
    glUseProgram(s_gl.field_actor.id);
    SetField(&s_gl.field_actor, scene, view);
    Set1i(&s_gl.field_actor, "u_actors", 0);
    DrawBatch(&s_gl.field_actor, s_batches.actors, s_batches.actor_vertices);
    glDisable(GL_BLEND);
    return true;
}

bool Lufia2Hd2dGlRender(const Lufia2Hd2dScene *scene,
                       const Lufia2Hd2dView *target_view,
                       int target_framebuffer) {
    if (!scene || !target_view || target_view->drawable_width <= 0 ||
        target_view->drawable_height <= 0 ||
        target_view->content_width <= 0 ||
        target_view->content_height <= 0 || !scene->width || !scene->height)
        return false;
    while (glGetError() != GL_NO_ERROR) {
    }

    /* Render at the target's size, or at the pixel budget if that is less;
     * everything below works in the render size. */
    Lufia2Hd2dView scaled = *target_view;
    const Lufia2Hd2dView *view = &scaled;
    {
        const float pixels = (float)target_view->drawable_width *
                             (float)target_view->drawable_height;
        if (pixels > kPixelBudget) {
            const float shrink = sqrtf(kPixelBudget / pixels);
            scaled.drawable_width =
                (int)((float)target_view->drawable_width * shrink + 0.5f);
            scaled.drawable_height =
                (int)((float)target_view->drawable_height * shrink + 0.5f);
            scaled.content_x =
                (int)((float)target_view->content_x * shrink + 0.5f);
            scaled.content_y =
                (int)((float)target_view->content_y * shrink + 0.5f);
            scaled.content_width =
                (int)((float)target_view->content_width * shrink + 0.5f);
            scaled.content_height =
                (int)((float)target_view->content_height * shrink + 0.5f);
        }
    }
    if (!EnsureReady() ||
        !EnsureTargets(view->drawable_width, view->drawable_height))
        return false;
    Upload(scene);

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    Finish finish = {0};
    if (scene->kind == LUFIA2_HD2D_WORLD_MAP) {
        if (!DrawWorld(scene, view, &finish))
            return false;
    } else if (scene->kind == LUFIA2_HD2D_MAP) {
        if (!DrawField(scene, view, &finish))
            return false;
    } else {
        DrawRoom(scene, view, &finish);
    }

    Bind(0, s_gl.scene.texture);
    glGenerateMipmap(GL_TEXTURE_2D);

    /* Glow: down the chain, then back up adding each level in. */
    glUseProgram(s_gl.down.id);
    Set1i(&s_gl.down, "u_source", 0);
    for (int level = 0; level < BLOOM_LEVELS; level++) {
        const Target *source =
            level ? &s_gl.bloom[level - 1] : &s_gl.scene;
        Bind(0, source->texture);
        Set2f(&s_gl.down, "u_texel", 1.0f / (float)source->width,
              1.0f / (float)source->height);
        Set1f(&s_gl.down, "u_threshold", level ? 0.0f : 0.60f);
        Fullscreen(&s_gl.bloom[level]);
    }
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glUseProgram(s_gl.up.id);
    Set1i(&s_gl.up, "u_source", 0);
    for (int level = BLOOM_LEVELS - 1; level > 0; level--) {
        const Target *source = &s_gl.bloom[level];
        Bind(0, source->texture);
        Set2f(&s_gl.up, "u_texel", 1.0f / (float)source->width,
              1.0f / (float)source->height);
        Fullscreen(&s_gl.bloom[level - 1]);
    }
    glDisable(GL_BLEND);

    /* Finish. */
    glUseProgram(s_gl.final.id);
    Set4f(&s_gl.final, "u_pic", (float)scene->width, (float)scene->height,
          1.0f / (float)scene->width, 1.0f / (float)scene->height);
    Set4f(&s_gl.final, "u_proj", kFocal, finish.centre_x, kHorizon, kEye);
    Set4f(&s_gl.final, "u_pp", 0.0f, 0.0f, 0.0f, (float)view->time);
    SetNdc(&s_gl.final, scene, view);
    Bind(0, s_gl.scene.texture);
    Bind(1, s_gl.bloom[0].texture);
    Bind(2, s_gl.texture[2]);
    Set1i(&s_gl.final, "u_scene", 0);
    Set1i(&s_gl.final, "u_bloom", 1);
    Set1i(&s_gl.final, "u_interface", 2);
    Set2f(&s_gl.final, "u_face", finish.face_dx, finish.face_dy);
    Set2f(&s_gl.final, "u_texel", 1.0f / (float)s_gl.width,
          1.0f / (float)s_gl.height);
    Set4f(&s_gl.final, "u_air", finish.air->ray_amount,
          finish.air->mote_amount, scene->brightness,
          finish.dust_where_lit ? 1.0f : 0.0f);
    Set3f(&s_gl.final, "u_ray", finish.air->ray);
    Set3f(&s_gl.final, "u_mote", finish.air->mote);
    Set1i(&s_gl.final, "u_waved", scene->wave != NULL);
    Set1f(&s_gl.final, "u_face_lit", scene->wave ? scene->brightness : 1.0f);
    if (scene->wave) {
        float wave[LUFIA2_HD2D_HEIGHT];
        for (unsigned y = 0; y < LUFIA2_HD2D_HEIGHT; y++)
            wave[y] = (float)scene->wave[y];
        glUniform1fv(Uniform(&s_gl.final, "u_wave"), LUFIA2_HD2D_HEIGHT,
                     wave);
    }
    Fullscreen(&s_gl.output);

    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(0);
    glUseProgram(0);
    if (target_framebuffer >= 0) {
        const bool same = s_gl.width == target_view->drawable_width &&
                          s_gl.height == target_view->drawable_height;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, s_gl.output.framebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)target_framebuffer);
        glBlitFramebuffer(0, 0, s_gl.width, s_gl.height, 0, 0,
                          target_view->drawable_width,
                          target_view->drawable_height, GL_COLOR_BUFFER_BIT,
                          same ? GL_NEAREST : GL_LINEAR);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)target_framebuffer);
    } else {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }

    const GLenum gl_error = glGetError();
    if (gl_error != GL_NO_ERROR) {
        SetError("OpenGL error 0x%04x while rendering", (unsigned)gl_error);
        s_gl.failed = true;
        s_gl.ready = false;
        return false;
    }
    return true;
}

/* Bottom-up framebuffer rows to a top-down ARGB8888 image. */
static uint8_t *ReadPixels(GLuint framebuffer, int x, int y, int width,
                           int height) {
    if (width <= 0 || height <= 0)
        return NULL;
    const size_t row = (size_t)width * 4;
    uint8_t *raw = (uint8_t *)malloc(row * (size_t)height);
    uint8_t *argb = (uint8_t *)malloc(row * (size_t)height);
    if (!raw || !argb) {
        free(raw);
        free(argb);
        return NULL;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(x, y, width, height, GL_BGRA, GL_UNSIGNED_BYTE, raw);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    for (int line = 0; line < height; line++)
        memcpy(argb + (size_t)line * row,
               raw + (size_t)(height - 1 - line) * row, row);
    free(raw);
    return argb;
}

uint8_t *Lufia2Hd2dGlReadback(int *width, int *height) {
    if (!s_gl.ready || !s_gl.width || !s_gl.height)
        return NULL;
    if (width) *width = s_gl.width;
    if (height) *height = s_gl.height;
    return ReadPixels(s_gl.output.framebuffer, 0, 0, s_gl.width,
                      s_gl.height);
}

uint8_t *Lufia2Hd2dGlReadDefault(int x, int y, int width, int height) {
    return ReadPixels(0, x, y, width, height);
}

void Lufia2Hd2dGlBlit(uint32_t texture, int x, int y, int width,
                      int height) {
    if (!EnsureReady())
        return;
    glDisable(GL_BLEND);
    glViewport(x, y, width, height);
    glUseProgram(s_gl.blit.id);
    Bind(0, texture);
    Set1i(&s_gl.blit, "u_source", 0);
    glBindVertexArray(s_gl.empty_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(0);
    glUseProgram(0);
}
