// Bike Race implementation by spooklol
/* FrameTee game module: Bike Race.
 *
 * Glue between FrameTee's game ABI and the physics in br_sim.c. Tracks are read
 * from data/games/bikerace/tracks/, which the start screen's APK import writes
 * from the user's own copy of the game (br_import.c); none ship with the module.
 *
 * The world can draw imported Bike Race artwork with independent hitbox overlays.
 *
 * Coordinates: the game is y-up and its tracks sit around y = 0, while FrameTee
 * is y-down and expects a level to occupy [0, w] x [0, h]. Each level therefore
 * gets a view origin: view = (x - origin.x, origin.y - y), with margins wide
 * enough that the follow camera never runs off the level's extent.
 */
#include <frametee/game_abi.h>

#include "br_import.h"
#include "br_replay.h"
#include "br_sim.h"
#include "br_ucl.h"

#include <cimgui.h>

#include <math.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef BR_HAS_FFMPEG
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>

/* PNG and JPEG art: Android decodes drawables by content, so a mod can ship a PNG named .webp. */
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "stb_image.h"

/* The overlays' text: the UI's font, drawn as sprites (see overlay_font). */
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#define stbrp_node br_stbrp_node /* cimgui.h has a type of this name too */
#include "imgui/imstb_truetype.h"
#undef stbrp_node
#endif

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#else
#include <dirent.h>
#include <pthread.h>
#include <unistd.h>
#endif

#define BR_ID_PREFIX "bikerace:"
#define BR_MAX_LEVELS 512
#define BR_FIXED_HALF 2.25f /* Fixed zoom: half the height shown, as the game's camera at racing speed */
#define BR_MARGIN_X 8.f /* the camera shows ~9 units across at full zoom-out */
#define BR_MARGIN_Y 5.f

/* Hitbox colours, shared with the prediction paths so both read the same. */
static const ft_color kWheelAir = {1.0f, 1.0f, 1.0f, 1.0f};    /* white */
static const ft_color kWheelGround = {0.7f, 0.7f, 0.7f, 1.0f}; /* white, slightly darkened: touching */
static const ft_color kHead = {1.0f, 0.0f, 0.0f, 1.0f};        /* red: crash shape */
static const ft_color kSpring = {0.5f, 0.5f, 0.5f, 1.0f};      /* grey: wheelbase, rider point after a crash */

/* ---- input ------------------------------------------------------------------- */

enum { IN_THROTTLE = 0, IN_BRAKE, IN_TILT, IN_ABILITY, IN_ABILITY2, IN_FIELD_COUNT };

typedef struct br_input_record {
  uint8_t throttle;
  uint8_t brake;
  uint8_t ability; /* 1 = the bike's ability is on (phase: a full ghost); a byte older records left 0 */
  uint8_t ability2; /* 1 = the second ability is on (Phase Monster Plane: the jump); the byte was padding, left 0 */
  float tilt_deg; /* device tilt angle in degrees, + tilts left (front wheel up) */
} br_input_record;

/* The ability lane is shown only while the selected track rides a bike with an ability
 * (ability_lane_update), so these flags change at run time. */
static ft_input_field kInputFields[IN_FIELD_COUNT] = {
    {"throttle", "Throttle", "Hold to accelerate", FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {0.4f, 1.0f, 0.55f, 1.0f}},
    {"brake", "Brake", "Hold to brake (wins over throttle)", FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {1.0f, 0.45f, 0.4f, 1.0f}},
    {"tilt", "Tilt", "Device tilt in degrees; + tilts left (front wheel up). The game saturates at about +-30", FT_INPUT_FLOAT,
     FT_INPUT_FLAG_TIMELINE_LANE | FT_INPUT_FLAG_RECORDING_MOUSE_X, 0, 0, 0, -30.f, 30.f, 0.f, NULL, 0,
     {0.45f, 0.7f, 1.0f, 1.0f}},
    {"ability", "Ability", "Bikes with an ability only: 1 = the ability is on, 0 = off (phase: passes through every line)",
     FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE | FT_INPUT_FLAG_EDITOR_HIDDEN, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {0.75f, 0.55f, 1.0f, 1.0f}},
    /* after the four fields of kInputSchemaV3, which reads the same records */
    {"ability2", "Ability 2", "Bikes with two abilities only: 1 = the second is on (Phase Monster Plane: the jump; Phase Magnet Plane: the magnet)",
     FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE | FT_INPUT_FLAG_EDITOR_HIDDEN, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {1.0f, 0.7f, 0.35f, 1.0f}},
};

/* The schema while the ability field was called "phase": the same record, so its projects open. */
static const ft_input_field kInputFieldsV2[4] = {
    {"throttle", "Throttle", "Hold to accelerate", FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {0.4f, 1.0f, 0.55f, 1.0f}},
    {"brake", "Brake", "Hold to brake (wins over throttle)", FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {1.0f, 0.45f, 0.4f, 1.0f}},
    {"tilt", "Tilt", "Device tilt in degrees; + tilts left (front wheel up). The game saturates at about +-30", FT_INPUT_FLOAT,
     FT_INPUT_FLAG_TIMELINE_LANE | FT_INPUT_FLAG_RECORDING_MOUSE_X, 0, 0, 0, -30.f, 30.f, 0.f, NULL, 0,
     {0.45f, 0.7f, 1.0f, 1.0f}},
    {"phase", "Phase", "Phase bike only", FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE | FT_INPUT_FLAG_EDITOR_HIDDEN, 0, 1, 0, 0.f,
     0.f, 0.f, NULL, 0, {0.75f, 0.55f, 1.0f, 1.0f}},
};

/* The schema before the phase field: the same record with that byte always 0, so its projects open. */
static const ft_input_field kInputFieldsV1[3] = {
    {"throttle", "Throttle", "Hold to accelerate", FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {0.4f, 1.0f, 0.55f, 1.0f}},
    {"brake", "Brake", "Hold to brake (wins over throttle)", FT_INPUT_BOOL, FT_INPUT_FLAG_TIMELINE_LANE, 0, 1, 0, 0.f, 0.f, 0.f, NULL, 0,
     {1.0f, 0.45f, 0.4f, 1.0f}},
    {"tilt", "Tilt", "Device tilt in degrees; + tilts left (front wheel up). The game saturates at about +-30", FT_INPUT_FLOAT,
     FT_INPUT_FLAG_TIMELINE_LANE | FT_INPUT_FLAG_RECORDING_MOUSE_X, 0, 0, 0, -30.f, 30.f, 0.f, NULL, 0,
     {0.45f, 0.7f, 1.0f, 1.0f}},
};

/* Only keys the editor leaves free, so none of its default shortcuts change. */
static const ft_input_control kInputControls[] = {
    {"throttle", "Throttle", "Accelerate", "Bike Race", "D", IN_THROTTLE, 1, 0, NULL},
    {"brake", "Brake", "Brake / backward", "Bike Race", "A", IN_BRAKE, 1, 0, NULL},
    /* Tilt keys nudge the angle once per press and it holds until nudged again (capped at
     * +-30, where the game saturates): K/L by 30, ;/' by 5 for fine control. */
    {"tilt_left", "Tilt left", "Nudge tilt +30 (front wheel up); it holds", "Bike Race", "K", IN_TILT, 30,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    {"tilt_right", "Tilt right", "Nudge tilt -30 (front wheel down); it holds", "Bike Race", "L", IN_TILT, -30,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    {"tilt_left_fine", "Tilt left (fine)", "Nudge tilt +5 (front wheel up); it holds", "Bike Race", "Semicolon", IN_TILT, 5,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    {"tilt_right_fine", "Tilt right (fine)", "Nudge tilt -5 (front wheel down); it holds", "Bike Race", "Apostrophe", IN_TILT, -5,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    /* Each press adds 1 and input_set keeps the low bit, so the key flips the ability between 1 and 0. */
    {"ability_toggle", "Ability toggle", "Bikes with an ability only: switch it on (1) or off (0); it holds (phase, magnet, monster extend)", "Bike Race", "W",
     IN_ABILITY, 1, FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    /* last, so kInputSchemaV3 can take the ones before it */
    {"ability2_toggle", "Ability 2 toggle", "Bikes with two abilities only: switch the second on (1) or off (0); it holds (jump, magnet)",
     "Bike Race", "S", IN_ABILITY2, 1, FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
};

static const ft_input_control kInputControlsV1[6] = {
    {"throttle", "Throttle", "Accelerate", "Bike Race", "D", IN_THROTTLE, 1, 0, NULL},
    {"brake", "Brake", "Brake / backward", "Bike Race", "A", IN_BRAKE, 1, 0, NULL},
    {"tilt_left", "Tilt left", "Nudge tilt +30 (front wheel up); it holds", "Bike Race", "K", IN_TILT, 30,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    {"tilt_right", "Tilt right", "Nudge tilt -30 (front wheel down); it holds", "Bike Race", "L", IN_TILT, -30,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    {"tilt_left_fine", "Tilt left (fine)", "Nudge tilt +5 (front wheel up); it holds", "Bike Race", "Semicolon", IN_TILT, 5,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
    {"tilt_right_fine", "Tilt right (fine)", "Nudge tilt -5 (front wheel down); it holds", "Bike Race", "Apostrophe", IN_TILT, -5,
     FT_CONTROL_PRESSED | FT_CONTROL_ADD, NULL},
};

static const ft_input_schema kInputSchemaV1 = {
    sizeof(ft_input_schema), 8, 4, kInputFieldsV1, 3, kInputControlsV1, 6, NULL, 0,
};
static const ft_input_schema kInputSchemaV2 = {
    sizeof(ft_input_schema), 8, 4, kInputFieldsV2, 4, kInputControlsV1, 6, NULL, 0,
};
/* The schema before Ability 2: the same record (its byte was padding, 0), the first four fields and their
 * seven controls. */
static const ft_input_schema kInputSchemaV3 = {
    sizeof(ft_input_schema), 8, 4, kInputFields, 4, kInputControls, 7, NULL, 0,
};
static const ft_input_schema *const kLegacySchemas[] = {&kInputSchemaV1, &kInputSchemaV2, &kInputSchemaV3};

static const ft_input_schema kInputSchema = {
    sizeof(ft_input_schema),
    sizeof(br_input_record),
    _Alignof(br_input_record),
    kInputFields,
    IN_FIELD_COUNT,
    kInputControls,
    (uint32_t)(sizeof(kInputControls) / sizeof(kInputControls[0])),
    kLegacySchemas,
    (uint32_t)(sizeof(kLegacySchemas) / sizeof(kLegacySchemas[0])),
};

/* ---- properties -------------------------------------------------------------- */

enum { PROP_BIKE = 0, PROP_BIKE_NAME, PROP_POSITION, PROP_VELOCITY, PROP_STATE, PROP_REAR_TOUCH, PROP_FRONT_TOUCH, PROP_BIKE_STYLE, PROP_COUNT };

static const ft_prop_desc kPlayerProps[PROP_COUNT] = {
    /* Which bike the track rides, as a bike code (bike_code): the game's bike type for a vanilla
     * bike, 1000 + n for added bike n. Picked in the Bike Race panel's bike list. */
    {"bike", "Bike", "Bike", NULL, FT_VALUE_INT, FT_PROP_WRITABLE | FT_PROP_STARTING, 0.0, 0.0},
    {"bike_name", "Bike name", "Bike", NULL, FT_VALUE_STRING, FT_PROP_SUMMARY, 0.0, 0.0},
    {"position", "Rider position", "Bike", "units", FT_VALUE_VEC2, FT_PROP_SUMMARY, 0.0, 0.0},
    {"velocity", "Rider velocity", "Bike", "units/s", FT_VALUE_VEC2, FT_PROP_SUMMARY, 0.0, 0.0},
    {"state", "Drive state", "Bike", NULL, FT_VALUE_INT, 0, 0.0, 0.0},
    {"rear_touch", "Rear wheel on ground", "Bike", NULL, FT_VALUE_BOOL, 0, 0.0, 0.0},
    {"front_touch", "Front wheel on ground", "Bike", NULL, FT_VALUE_BOOL, 0, 0.0, 0.0},
    /* The look picked for the bike (kBikeStyles): its game type * 10 + the style, 0 for the bike's own look.
     * It names the bike so that it only applies to that one. */
    {"bike_style", "Bike style", "Bike", NULL, FT_VALUE_INT, FT_PROP_WRITABLE | FT_PROP_STARTING, 0.0, 0.0},
};

/* The wheels, as entities of their own so the editor's prediction draws where each one goes
 * (it traces every non-player class with a "position"). */
enum { WPROP_POSITION = 0, WPROP_WHEEL, WPROP_ON_GROUND, WPROP_COUNT };
enum { WHEEL_FRONT = 0, WHEEL_REAR = 1, WHEEL_COUNT = 2 };

static const ft_prop_desc kWheelProps[WPROP_COUNT] = {
    {"position", "Wheel centre", "Wheel", "units", FT_VALUE_VEC2, FT_PROP_SUMMARY, 0.0, 0.0},
    {"wheel", "Wheel (0 front, 1 rear)", "Wheel", NULL, FT_VALUE_INT, FT_PROP_IDENTITY, 0.0, 0.0},
    {"on_ground", "On ground", "Wheel", NULL, FT_VALUE_BOOL, 0, 0.0, 0.0},
};

enum { CLASS_PLAYER = 0, CLASS_WHEEL = 1, CLASS_COUNT };

static const ft_entity_class kEntityClasses[CLASS_COUNT] = {
    {"player", "Rider", kPlayerProps, PROP_COUNT},
    {"wheel", "Wheel", kWheelProps, WPROP_COUNT},
};

/* Follow first, so a fresh project starts on the bike; recordings always follow. */
enum { CAM_FOLLOW = 0, CAM_FREE, CAM_COUNT };

static const ft_camera_mode kCameraModes[CAM_COUNT] = {
    {"follow", "Follow rider", "The game's own framing: leads the bike and zooms out with speed. Always used while recording",
     FT_CAMERA_MODE_DIRECTED},
    {"free", "Free", "Pan and zoom by hand", FT_CAMERA_MODE_FREE},
};

/* ---- handles ----------------------------------------------------------------- */

struct ft_level {
  br_track track;
  struct br_track_visual *track_visual;
  int32_t track_visual_count;
  char id[64];
  char name[64];
  int world, level; /* -1 for a level opened from a file */
  br_vec origin;    /* game point drawn at view (0, 0) */
  float view_w, view_h;
  uint8_t *raw; /* original file bytes, kept for project serialization */
  size_t raw_size;
  ft_mesh *track_surface_mesh;
  ft_mesh *track_backdrop_mesh;
  ft_mesh *track_post_mesh; /* cliff-face edge columns at ground run ends (p015jb.b.c) */
  ft_mesh *track_classic_mesh; /* the game's Solid Ground off look: thin red strips (track_classic_build) */
  bool track_classic_ready;
  bool track_mesh_ready;
  bool track_mesh_failed; /* building it ran out of memory once: hitboxes only, not retried */
};

typedef struct br_track_visual {
  br_vec a, b, c, d;
  int32_t type;
  bool dirt_side;
} br_track_visual;

static struct ft_game *g_edit_game; /* the game br_edit_set_level_track edits (one per module) */

struct ft_world {
  const ft_level *level;
  int32_t tick;
  br_bike bike;
  int32_t finish_tick; /* -1 until the finish is crossed */
  int32_t crash_tick;  /* -1 until a crash */
  float tilt_deg;      /* last tilt input, for display */
  /* Follow camera, stepped once per tick like the game's, so seeking reproduces it. */
  br_vec cam;     /* centre, game coordinates */
  float cam_half; /* half the visible height, game units */
  /* The last tick's inputs, for display: bit IN_THROTTLE, IN_BRAKE, IN_ABILITY, IN_ABILITY2. It sits in what
   * was the padding at the end, so a saved world keeps its size (older ones have 0 here). */
  uint8_t held;
  uint8_t style; /* the bike's look: 1 + its place in kBikeStyles, 0 for its own; in the padding too */
};
_Static_assert(offsetof(ft_world, style) < offsetof(ft_world, cam_half) + sizeof(float) + _Alignof(ft_world), "ft_world.style must stay in the padding");
_Static_assert(sizeof(ft_world) == (offsetof(ft_world, cam_half) + sizeof(float) + _Alignof(ft_world) - 1) / _Alignof(ft_world) * _Alignof(ft_world),
               "ft_world.held must stay in the padding: projects store this struct");

struct ft_game {
  const ft_engine_api *engine;
  const ft_level *current_level; /* the level most recently opened */
  bool render_game_assets;
  bool render_background_asset;
  bool render_track_asset;
  bool render_solid_ground; /* the game's Solid Ground option: off draws the classic thin red track */
  bool render_hitboxes;
  bool render_tilt_indicator;
  bool render_inputs;
  bool render_timer;
  bool render_fixed_zoom; /* the camera keeps one zoom (BR_FIXED_HALF) instead of zooming with speed */
  /* Where the bike was at the savestate, taken from the worlds drawn around its tick (on screen when
   * the savestate is made), so marking it never asks the timeline for another tick. `recent` keeps
   * the bike of the last ticks drawn, as a savestate made mid-take may land a tick or two back. */
  struct { int32_t world, tick; br_vec pos; } recent[64];
  bool savestate_mark_valid;
  int32_t savestate_mark_world, savestate_mark_tick;
  br_vec savestate_mark_pos;
  ft_pipeline *track_pipeline;
  bool track_pipeline_failed; /* the track shaders would not load: not retried every frame */
};

enum { SETTING_RENDER_BIKE_ASSET = 0, SETTING_RENDER_BACKGROUND_ASSET, SETTING_RENDER_TRACK_ASSET, SETTING_RENDER_HITBOXES,
       SETTING_RENDER_TILT_INDICATOR, SETTING_RENDER_SOLID_GROUND, SETTING_RENDER_FIXED_ZOOM, SETTING_RENDER_INPUTS,
       SETTING_RENDER_TIMER, SETTING_COUNT };
static const ft_setting_desc kRenderSettings[SETTING_COUNT] = {
    {"render_game_assets", "Bike art", "Show the imported Bike Race bike bodies and wheels.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_background_asset", "Background", "Show the imported map background layers.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_track_asset", "Track art", "Show the imported textured map surfaces and the finish flag.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_hitboxes", "Hitboxes", "Show the bike collision points, wheels, frame lines and the out of bounds line.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_tilt_indicator", "Tilt indicator", "Show the phone's tilt as a rotating rectangle in the top right corner, with a bar under it marking where the mouse is while recording.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_solid_ground", "Solid ground", "The game's Solid Ground option. On: the textured road with dirt under it. Off: the classic look, a thin red strip along the track and no dirt.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_fixed_zoom", "Fixed zoom", "Follow rider keeps one zoom, as the game's at racing speed, instead of starting zoomed in and zooming out as the bike speeds up.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_inputs", "Show inputs", "Show gas and brake in the top right corner, lit while held, and the bike's abilities if it has any.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
    {"render_timer", "Show timer", "Show the run's time at the top. It stops at the finish or a crash.", "Bike Race", FT_VALUE_BOOL, 0, 1, FT_SETTING_RENDER},
};

static uint32_t setting_count(ft_game *game) { (void)game; return SETTING_COUNT; }

static const ft_setting_desc *setting_desc(ft_game *game, uint32_t index) {
  (void)game;
  return index < SETTING_COUNT ? &kRenderSettings[index] : NULL;
}

static bool setting_get(ft_game *game, uint32_t index, ft_value *out) {
  if (!game || !out || index >= SETTING_COUNT) return false;
  out->kind = FT_VALUE_BOOL;
  switch (index) {
    case SETTING_RENDER_BIKE_ASSET: out->as.b = game->render_game_assets; break;
    case SETTING_RENDER_BACKGROUND_ASSET: out->as.b = game->render_background_asset; break;
    case SETTING_RENDER_TRACK_ASSET: out->as.b = game->render_track_asset; break;
    case SETTING_RENDER_TILT_INDICATOR: out->as.b = game->render_tilt_indicator; break;
    case SETTING_RENDER_SOLID_GROUND: out->as.b = game->render_solid_ground; break;
    case SETTING_RENDER_FIXED_ZOOM: out->as.b = game->render_fixed_zoom; break;
    case SETTING_RENDER_INPUTS: out->as.b = game->render_inputs; break;
    case SETTING_RENDER_TIMER: out->as.b = game->render_timer; break;
    default: out->as.b = game->render_hitboxes; break;
  }
  return true;
}

static bool setting_set(ft_game *game, uint32_t index, const ft_value *value) {
  if (!game || !value || value->kind != FT_VALUE_BOOL || index >= SETTING_COUNT) return false;
  switch (index) {
    case SETTING_RENDER_BIKE_ASSET: game->render_game_assets = value->as.b; break;
    case SETTING_RENDER_BACKGROUND_ASSET: game->render_background_asset = value->as.b; break;
    case SETTING_RENDER_TRACK_ASSET: game->render_track_asset = value->as.b; break;
    case SETTING_RENDER_HITBOXES: game->render_hitboxes = value->as.b; break;
    case SETTING_RENDER_TILT_INDICATOR: game->render_tilt_indicator = value->as.b; break;
    case SETTING_RENDER_SOLID_GROUND: game->render_solid_ground = value->as.b; break;
    case SETTING_RENDER_FIXED_ZOOM: game->render_fixed_zoom = value->as.b; break;
    case SETTING_RENDER_INPUTS: game->render_inputs = value->as.b; break;
    case SETTING_RENDER_TIMER: game->render_timer = value->as.b; break;
  }
  return true;
}

/* ---- track index (shared with the splash, which has no game handle) --------- */

typedef struct index_entry {
  int world, level;
  char file[48];
  int segs;
} index_entry;

static unsigned g_level_opens; /* levels opened so far (a replay from the maps menu waits for its own) */
static index_entry g_index[BR_MAX_LEVELS];
static int g_index_count = -1; /* -1: not loaded yet */

/* The module's data directory (data/games/bikerace), worked out while the engine knows which game
 * is calling, so later callbacks (a file dialog's answer) write to the same place. */
static char g_data_dir[1024];

static ft_vec2 to_view(const ft_level *level, br_vec v);

/* The game uses one complete rider-and-bike sprite for each visual bike.  The
 * selected physics bikes share visuals where the game shares a drawable. */
typedef struct br_bike_sprite {
  ft_texture *texture;
  ft_atlas *atlas;
  uint32_t width, height;
  uint32_t art_size; /* the whole picture's width (bodies only) */
  int state; /* 0 not loaded, 1 loaded, -1 absent/unreadable */
} br_bike_sprite;

/* How a bike is drawn: body art, its layout, and its wheels. */
typedef struct br_bike_visual {
  float scale, offset_x, offset_y, crop_w, crop_h;
  char sprite[64]; /* body art in bike_assets/ */
  char wheel[64];  /* the bike's own wheel art in bike_assets/, "" for the shared wheel */
  int wheel_style; /* which of the shared wheel's three drawings */
} br_bike_visual;

#define BR_MAX_BIKES 256

/* For the built-in bike table (no bikes.txt yet): values copied from the game's per-bike K.P/K.Q
 * body layout and e0.J crop table. An import replaces these with the game's own tables. */
static const br_bike_visual kBuiltinVisuals[17] = {
    {.53866667f, 0.f, -.01f, .7890625f, .6640625f, "m00.webp", "", 0},
    {.61333334f, -.04f, .015f, .8984375f, .6640625f, "m09.webp", "", 0},
    {.50666666f, .02f, -.01f, .7890625f, .703125f, "m05.webp", "", 0},
    {.53866667f, 0.f, -.01f, .78125f, .6640625f, "m13.webp", "", 0},
    {.53866667f, 0.f, .016f, .76171875f, .6640625f, "m08.webp", "", 0},
    {.53866667f, -.0235f, 0.f, .765625f, .63671875f, "m07.webp", "", 0},
    {.7066667f, -.053f, -.065f, 1.f, .61328125f, "m10.webp", "", 0},
    {.71466666f, .01f, -.033f, 1.f, .67578125f, "m06.webp", "", 2},
    {.47733334f, -.044f, 0.f, .69140625f, .65625f, "m23.webp", "santa_wheel.webp", 0},
    {.7066667f, -.053f, -.065f, 1.f, .61328125f, "m77.webp", "", 0},
    {.528f, 0.f, -.01f, .8359375f, .74609375f, "m28.webp", "", 0},
    {.52533334f, -.03f, .01f, .7890625f, .7421875f, "m31.webp", "", 0},
    {.5226667f, -.025f, .01f, .8125f, .72265625f, "m26.webp", "", 0},
    {.52533334f, -.012f, .01f, .80078125f, .7265625f, "m27.webp", "", 0},
    {.5226667f, -.013f, -.01f, .7890625f, .7734375f, "m36.webp", "", 0},
    {.7066667f, -.01f, .06f, .9921875f, .9921875f, "m_doorbuster.webp", "doorbuster_wheel.webp", 0},
    {.7066667f, -.01f, .06f, .9921875f, .9921875f, "m_black_thunder.webp", "black_thunder_wheel.webp", 0},
};

/* The bikes in use: bikes.txt from the import when there is one, otherwise the built-in table. */
static br_bike_visual g_visuals[BR_MAX_BIKES];
static int32_t g_visual_count;

static const br_bike_visual *bike_visual(int32_t bike) {
  if (g_visual_count <= 0) return &kBuiltinVisuals[0];
  return &g_visuals[bike >= 0 && bike < g_visual_count ? bike : 0];
}

static br_bike_sprite g_bike_sprites[BR_MAX_BIKES];
/* Wheel art by file name; slot 0 is the shared wheel (three drawings in the first world atlas). */
#define BR_MAX_WHEELS 16
static br_bike_sprite g_wheel_sprites[BR_MAX_WHEELS];
static char g_wheel_files[BR_MAX_WHEELS][64] = {"bikerace_textura1.webp"};
enum { MAP_ATLAS_DEFAULT_1, MAP_ATLAS_DEFAULT_2, MAP_ATLAS_DEFAULT_3, MAP_ATLAS_DEFAULT_4, MAP_ATLAS_DEFAULT_5,
       MAP_ATLAS_DEFAULT_6, MAP_ATLAS_JULY, MAP_ATLAS_CHRISTMAS, MAP_ATLAS_EASTER, MAP_ATLAS_HALLOWEEN,
       MAP_ATLAS_HOLIDAY, MAP_ATLAS_SUPERBOWL, MAP_ATLAS_THANKSGIVING, MAP_ATLAS_SPEED, MAP_ATLAS_MOON, MAP_ATLAS_COUNT };
static const char *const kMapAtlasFiles[MAP_ATLAS_COUNT] = {
    "bikerace_textura1.webp", "bikerace_textura2.webp", "bikerace_textura3.webp", "bikerace_textura4.webp",
    "bikerace_textura5.webp", "bikerace_textura6.webp", "bikerace_textura_4thjuly.webp", "bikerace_textura_christmas.webp",
    "bikerace_textura_easter.webp", "bikerace_textura_halloween.webp", "bikerace_textura_holiday1.webp",
    "bikerace_textura_superbowl.webp", "bikerace_textura_thanksgiving.webp",
    /* the iOS challenge worlds' atlases (same layout), which tools/ios_worlds.py extracts */
    "bikerace_textura_speed_world.webp", "bikerace_textura_moon_world.webp",
};
static br_bike_sprite g_map_atlases[MAP_ATLAS_COUNT];
static br_bike_sprite g_track_textures[6];
static const char *const kTrackTextureFiles[6] = {"pista_mundo1.webp", "pista_mundo2.webp", "pista_mundo3.webp",
                                                   "pista_mundo4.webp", "pista_mundo5.webp", "pista_mundo6.webp"};

/* The styles a bike can be given instead of its own look, which is style 1 in the game (its skins, from 8.34.2 on;
 * the table Ca/X there). The art is mNN_skinK.webp; its crop and its shift from the bike's own art are in
 * the art's pixels. */
typedef struct br_bike_style {
  uint8_t type, style; /* the game's bike type, and which style: 1 or 2 past its own */
  const char *file;    /* in bike_assets/ */
  float crop_w, crop_h, shift_x, shift_y;
} br_bike_style;

static const br_bike_style kBikeStyles[] = {
    {3, 1, "m13_skin1.webp", 212.f, 175.f, -3.22f, 4.48f}, {3, 2, "m13_skin2.webp", 222.f, 186.f, -7.99f, 10.57f},
    {4, 1, "m15_skin1.webp", 198.f, 162.f, -3.5f, -1.5f}, {4, 2, "m15_skin2.webp", 199.f, 164.f, -3.0f, -2.5f},
    {5, 1, "m14_skin1.webp", 218.f, 176.f, -1.0f, -0.5f}, {5, 2, "m14_skin2.webp", 218.f, 177.f, -1.0f, -1.0f},
    {6, 1, "m11_skin1.webp", 203.f, 204.f, 0.5f, -8.07f}, {6, 2, "m11_skin2.webp", 203.f, 166.f, 0.5f, 1.82f},
    {7, 1, "m02_skin1.webp", 187.f, 170.f, -0.5f, -3.0f}, {7, 2, "m02_skin2.webp", 187.f, 165.f, -0.5f, -0.5f},
    {8, 1, "m03_skin1.webp", 187.f, 174.f, -0.5f, -5.0f}, {8, 2, "m03_skin2.webp", 187.f, 167.f, -0.5f, -1.5f},
    {9, 1, "m04_skin1.webp", 188.f, 169.f, 0.0f, -2.5f}, {9, 2, "m04_skin2.webp", 188.f, 169.f, 0.0f, -2.5f},
    {10, 1, "m12_skin1.webp", 218.f, 185.f, -8.46f, -0.27f}, {10, 2, "m12_skin2.webp", 227.f, 175.f, -12.71f, 5.38f},
    {11, 1, "m07_skin1.webp", 194.f, 166.f, -1.0f, 0.5f}, {11, 2, "m07_skin2.webp", 194.f, 166.f, -1.0f, 0.5f},
    {12, 1, "m10_skin1.webp", 264.f, 146.f, 0.44f, -7.96f}, {12, 2, "m10_skin2.webp", 262.f, 168.f, 1.76f, 4.18f},
    {13, 1, "m01_skin1.webp", 210.f, 180.f, -2.0f, -1.0f}, {13, 2, "m01_skin2.webp", 209.f, 178.f, -2.5f, 0.0f},
    {15, 1, "m08_skin1.webp", 187.f, 185.f, -4.0f, -7.5f}, {15, 2, "m08_skin2.webp", 188.f, 169.f, -3.5f, 0.5f},
    {16, 1, "m18_skin1.webp", 246.f, 144.f, 2.88f, -7.76f}, {16, 2, "m18_skin2.webp", 246.f, 143.f, 5.02f, -6.24f},
    {22, 1, "m28_skin1.webp", 219.f, 195.f, -1.78f, -5.24f}, {22, 2, "m28_skin2.webp", 213.f, 191.f, -0.5f, -1.0f},
    {23, 1, "m31_skin1.webp", 203.f, 189.f, 0.87f, 1.74f}, {23, 2, "m31_skin2.webp", 212.f, 190.f, -4.88f, 2.62f},
    {24, 1, "m26_skin1.webp", 207.f, 185.f, -0.5f, -2.09f}, {24, 2, "m26_skin2.webp", 207.f, 185.f, -0.5f, -2.09f},
    {25, 1, "m30_skin1.webp", 211.f, 190.f, -1.0f, -14.0f}, {25, 2, "m30_skin2.webp", 211.f, 186.f, -1.0f, -12.0f},
    {26, 1, "m29_skin1.webp", 213.f, 197.f, -2.84f, -1.8f}, {26, 2, "m29_skin2.webp", 213.f, 199.f, -2.84f, -2.91f},
    {27, 1, "m25_skin1.webp", 215.f, 187.f, -0.5f, -0.6f}, {27, 2, "m25_skin2.webp", 216.f, 188.f, 0.0f, -2.12f},
    {28, 1, "m27_skin1.webp", 204.f, 185.f, -0.5f, 0.5f}, {28, 2, "m27_skin2.webp", 205.f, 186.f, 0.0f, 0.0f},
    {29, 1, "m33_skin1.webp", 202.f, 190.f, -0.5f, -0.5f}, {29, 2, "m33_skin2.webp", 203.f, 190.f, 0.0f, -0.5f},
    {30, 1, "m32_skin1.webp", 210.f, 195.f, 5.47f, -0.22f}, {30, 2, "m32_skin2.webp", 210.f, 194.f, 5.47f, 0.26f},
    {31, 1, "m34_skin1.webp", 215.f, 192.f, 0.0f, 0.0f}, {31, 2, "m34_skin2.webp", 215.f, 194.f, 0.0f, -0.97f},
    {32, 1, "m35_skin1.webp", 196.f, 191.f, 0.5f, 0.0f}, {32, 2, "m35_skin2.webp", 196.f, 191.f, 0.5f, 0.0f},
    {33, 1, "m36_skin1.webp", 201.f, 201.f, -0.5f, -0.47f}, {33, 2, "m36_skin2.webp", 200.f, 197.f, -1.0f, 1.47f},
    {34, 1, "m37_skin1.webp", 204.f, 194.f, -0.5f, 0.81f}, {34, 2, "m37_skin2.webp", 204.f, 194.f, -0.5f, 0.81f},
};
#define BR_STYLE_COUNT ((int)(sizeof(kBikeStyles) / sizeof(kBikeStyles[0])))
static br_bike_sprite g_style_sprites[BR_STYLE_COUNT];
static int8_t g_style_files[BR_STYLE_COUNT]; /* whether its art is there: 0 not looked yet, 1 yes, -1 no */

/* The place in kBikeStyles of a bike type's style, or -1. */
static int bike_style_find(int32_t type, int64_t style) {
  for (int i = 0; i < BR_STYLE_COUNT; ++i)
    if (kBikeStyles[i].type == type && kBikeStyles[i].style == style) return i;
  return -1;
}

static const char *bike_sprite_file(int32_t bike) { return bike_visual(bike)->sprite; }

/* The wheel slot for a bike: 0 for the shared wheel, otherwise its own art (added on first use). */
static int bike_wheel_slot(int32_t bike) {
  const char *file = bike_visual(bike)->wheel;
  if (!file[0]) return 0;
  for (int i = 1; i < BR_MAX_WHEELS; ++i) {
    if (!g_wheel_files[i][0]) {
      snprintf(g_wheel_files[i], sizeof(g_wheel_files[i]), "%s", file);
      return i;
    }
    if (strcmp(g_wheel_files[i], file) == 0) return i;
  }
  return 0;
}

/* ---- bikes from the import (bikes.txt) ------------------------------------------- */

static bool parse_hex_float(const char **p, float *out) {
  char *end = NULL;
  const unsigned long bits = strtoul(*p, &end, 16);
  if (end == *p) return false;
  const uint32_t u = (uint32_t)bits;
  memcpy(out, &u, 4);
  *p = end;
  return true;
}

static bool parse_int(const char **p, int *out) {
  char *end = NULL;
  const long v = strtol(*p, &end, 10);
  if (end == *p) return false;
  *out = (int)v;
  *p = end;
  return true;
}

/* Copies one tab-separated field; returns false if the line ends first. */
static bool parse_field(const char **p, char *out, size_t size) {
  const char *s = *p, *e = strchr(s, '\t');
  if (!e) e = s + strlen(s);
  const size_t n = (size_t)(e - s) < size ? (size_t)(e - s) : size - 1;
  memcpy(out, s, n);
  out[n] = 0;
  *p = *e ? e + 1 : e;
  return n > 0;
}

/* Which of the shared wheel's three drawings a bike type uses, as K.a picks them by the type's ordinal:
 * Halloween (17) e0.w, Ultra (14), Rainbow (78) and Moon (79) e0.x, every other type e0.v. Santa (19)
 * and the Black Friday bikes (90-92) have their own wheel files, which bikes.txt names. */
static int bike_wheel_style(int type) {
  switch (type) {
    case 17: return 1;
    case 14: case 78: case 79: return 2;
    default: return 0;
  }
}

/* One bikes.txt line: type number, id, name, then physics and layout (see README.md). */
static bool parse_bike_line(const char *line, br_bike_params *b, br_bike_visual *v, char *id, size_t id_size, char *name,
                            size_t name_size) {
  const char *p = line;
  int type = 0, unb = 0, body = 0, rev = 0, awd = 0, extra = 0;
  char num[16], floats[512];
  if (!parse_field(&p, num, sizeof(num)) || !parse_field(&p, id, id_size) || !parse_field(&p, name, name_size) ||
      !parse_field(&p, floats, sizeof(floats)))
    return false;
  const char *q = num;
  if (!parse_int(&q, &type)) return false;
  memset(b, 0, sizeof(*b));
  memset(v, 0, sizeof(*v));
  q = floats;
  float g[2];
  const bool ok = parse_hex_float(&q, &b->top_speed) && parse_hex_float(&q, &b->power) && parse_hex_float(&q, &b->brake) &&
                  parse_hex_float(&q, &b->lean_gain) && parse_hex_float(&q, &b->wheel_torque) && parse_hex_float(&q, &b->front_x) &&
                  parse_hex_float(&q, &b->rear_x) && parse_hex_float(&q, &g[0]) && parse_hex_float(&q, &g[1]) &&
                  parse_int(&q, &unb) && parse_int(&q, &body) && parse_int(&q, &rev) && parse_int(&q, &awd) && parse_int(&q, &extra) &&
                  parse_hex_float(&q, &v->scale) && parse_hex_float(&q, &v->offset_x) && parse_hex_float(&q, &v->offset_y) &&
                  parse_hex_float(&q, &v->crop_w) && parse_hex_float(&q, &v->crop_h);
  if (!ok) return false;
  b->gravity = (br_vec){g[0], g[1]};
  b->level_mult = 1.0f;
  b->unbreakable = unb != 0;
  b->body_collides = body != 0;
  b->reverse = rev != 0;
  b->all_wheel = awd != 0;
  b->extra_chances = extra;
  b->game_type = type;
  b->id = id;
  b->name = name;
  parse_field(&p, v->sprite, sizeof(v->sprite));
  parse_field(&p, v->wheel, sizeof(v->wheel));
  if (strcmp(v->sprite, "-") == 0) v->sprite[0] = 0;
  if (strcmp(v->wheel, "-") == 0) v->wheel[0] = 0;
  v->wheel_style = bike_wheel_style(type);
  return true;
}

/* ---- bike codes ---------------------------------------------------------------------
 * A track's bike is stored and shown as a code, not as its place in the bike list (which shifts when
 * bikes are added or a reimport drops them):
 *   - a vanilla bike (from the main APK import: an id with no "@mod") is its game bike type, the
 *     number the game itself uses (Thunder Phantom 69, Black Thunder 92); unused types have none;
 *   - a modded bike (added from another APK: "id@mod") is BR_BIKE_MODDED_BASE + its place among the
 *     added bikes, counting from 1;
 *   - an iOS bike (add_ios_bikes) is BR_IOS_TYPE + the game bike type;
 *   - with only the built-in table (no import yet), the code is the table number;
 *   - a custom bike (made in the editor, see br_custom_*) is BR_BIKE_CUSTOM_BASE + its slot: 2000 is the
 *     phase test bike, 2001-2003 the offline mod's Magnet, Monster and Plane bikes, 2004 the Phase Monster
 *     Plane bike, 2005 the Phase Magnet Plane bike, 2006 on the bikes made with Create bike (they started
 *     lower in projects from before some of these: such projects are moved up, see bike_check_run). */
#define BR_BIKE_MODDED_BASE 1000
#define BR_BIKE_CUSTOM_BASE 2000
#define BR_IOS_TYPE 900 /* the iOS versions of vanilla bikes: this + the game type (978 Rainbow, 979 Moon) */
#define BR_IOS_RAINBOW_ID "rainbow_ios"

/* set when "Keep saved stats" turned the built-in table into a list of its own: its first g_builtin_n
 * bikes still go by their table number (they have no game type) */
static bool g_builtin_list;
static int32_t g_builtin_n;

static bool bike_is_custom(int32_t index) { return index >= BR_CUSTOM_INDEX && index - BR_CUSTOM_INDEX < br_custom_count(); }

static bool bike_is_modded(int32_t index) {
  const br_bike_params *b = br_bike_get(index);
  return br_bikes_imported() && b->id && strchr(b->id, '@') != NULL;
}

static int32_t bike_code(int32_t index) {
  if (index >= BR_CUSTOM_INDEX) return bike_is_custom(index) ? BR_BIKE_CUSTOM_BASE + (index - BR_CUSTOM_INDEX) : 0;
  if (!br_bikes_imported() || index < 0 || index >= br_bike_count()) return index < 0 ? 0 : index;
  if (bike_is_modded(index)) {
    int32_t n = 0;
    for (int32_t i = 0; i <= index; ++i) n += bike_is_modded(i) ? 1 : 0;
    return BR_BIKE_MODDED_BASE + n;
  }
  if (g_builtin_list) return index;
  return br_bike_get(index)->game_type;
}

/* The bike list number of a vanilla game type, or -1 when no vanilla bike has it (an unused slot). */
static int32_t bike_vanilla_index(int32_t type) {
  for (int32_t i = 0; i < br_bike_count(); ++i)
    if (!bike_is_modded(i) && br_bike_get(i)->game_type == type) return i;
  return -1;
}

/* The bike list number of modded bike n (from 1), or -1. */
static int32_t bike_modded_index(int32_t n) {
  for (int32_t i = 0, k = 0; i < br_bike_count(); ++i)
    if (bike_is_modded(i) && ++k == n) return i;
  return -1;
}

/* A bike code back to the bike list; a code with no bike (an unused slot, a removed mod) rides bike 0. */
static int32_t bike_from_code(int64_t code) {
  int32_t index = -1;
  if (code >= BR_BIKE_CUSTOM_BASE)
    index = code - BR_BIKE_CUSTOM_BASE < br_custom_count() ? BR_CUSTOM_INDEX + (int32_t)(code - BR_BIKE_CUSTOM_BASE) : -1;
  else if (!br_bikes_imported()) index = code >= 0 && code < br_bike_count() ? (int32_t)code : 0;
  else if (code > BR_BIKE_MODDED_BASE) index = bike_modded_index((int32_t)(code - BR_BIKE_MODDED_BASE));
  else if (g_builtin_list) index = code >= 0 && code < g_builtin_n ? (int32_t)code : 0;
  else if (code >= 0) index = bike_vanilla_index((int32_t)code);
  return index >= 0 ? index : 0;
}

/* How a bike's code is shown: "69", or "Mod 3" for an added bike. */
static void bike_code_label(int32_t index, char *out, size_t size) {
  const int32_t code = bike_code(index);
  static const char *const fixed[BR_CUSTOM_FIXED] = {"Phase", "Magnet", "Monster", "Plane", "Phase Monster Plane", "Phase Magnet Plane"};
  if (code >= BR_BIKE_CUSTOM_BASE && code < BR_BIKE_CUSTOM_BASE + BR_CUSTOM_FIXED) snprintf(out, size, "%s", fixed[code - BR_BIKE_CUSTOM_BASE]);
  else if (code > BR_BIKE_CUSTOM_BASE) snprintf(out, size, "Custom %d", code - BR_BIKE_CUSTOM_BASE);
  else if (code > BR_BIKE_MODDED_BASE) snprintf(out, size, "Mod %d", code - BR_BIKE_MODDED_BASE);
  else snprintf(out, size, "%d", code);
}

/* The imported game's version ("8.33.0"), "" when not known, and whether that game rounds the tilt
 * (br_set_tilt_rounding). A new project rides as the imported game does; a saved one keeps its own. */
static char g_apk_version[64];
static bool g_apk_rounds_tilt;
static bool g_project_tilt; /* a project's data was just read: the level opening next is its own */
static bool g_project_fits; /* br_edit_project_refused: the project opening next may ride as the imported game */
#define BR_VERSION_SIZE 24
static char g_uploaded_code[8]; /* the share code this project's level was uploaded under, "" when it was not */
static char g_project_version[BR_VERSION_SIZE]; /* the game version the open project is for, "" when not known */

static void load_apk_version(const ft_engine_api *engine) {
  char path[1024];
  g_apk_version[0] = '\0';
  engine->resolve_data_path("apk_version.txt", path, sizeof(path));
  void *data = NULL;
  size_t size = 0;
  if (engine->read_file(path, &data, &size) && data)
    snprintf(g_apk_version, sizeof(g_apk_version), "%.*s", (int)(size < 63 ? size : 63), (const char *)data);
  if (data) engine->free_file_data(data);
  int major = 0, minor = 0;
  if (sscanf(g_apk_version, "%d.%d", &major, &minor) == 2) {
    g_apk_rounds_tilt = major > 8 || (major == 8 && minor >= 33);
    return;
  }
  /* Imported before the version was kept: 8.33.0 is also what raised the Doorbuster's brake from 12 to 24. */
  const int32_t doorbuster = bike_vanilla_index(91);
  g_apk_rounds_tilt = br_bikes_imported() && doorbuster >= 0 && br_bike_get(doorbuster)->brake == 24.f;
}

/* A level opened: a new project's takes the imported game's tilt. */
static void level_opened(ft_game *game, ft_level *level) {
  game->current_level = level, ++g_level_opens;
  if (!g_project_tilt) {
    br_set_tilt_rounding(g_apk_rounds_tilt);
    snprintf(g_project_version, sizeof(g_project_version), "%.23s", g_apk_version);
    g_uploaded_code[0] = '\0';
  }
  g_project_tilt = false;
}

/* The iOS game's Rainbow and Moon bikes (8.3.1), which are not in the APK: Regular's stats there, with the
 * Rainbow's physics running 1.68 times as fast and the Moon's gravity 0.165 of it. They take the art of the
 * two bikes imported under those names, which have Bike Race Plus's numbers (the iODroid ones). */
static int32_t add_ios_bikes(br_bike_params *bikes, br_bike_visual *visuals, char (*ids)[64], char (*names)[128], int32_t count) {
  static const struct {
    int32_t type;
    const char *id, *name;
    float time_scale, gravity;
  } ios[] = {{78, BR_IOS_RAINBOW_ID, "Rainbow Bike", 1.68f, 1.f}, {79, "moon_ios", "Moon Bike", 0.f, 0.165f}};
  int32_t regular = -1;
  for (int32_t i = 0; i < count && regular < 0; ++i)
    if (bikes[i].game_type == 0 && !strchr(ids[i], '@')) regular = i;
  const int32_t imported = count;
  for (size_t k = 0; k < sizeof(ios) / sizeof(ios[0]); ++k)
    for (int32_t i = 0; i < imported && regular >= 0 && count < BR_MAX_BIKES; ++i) {
      if (bikes[i].game_type != ios[k].type || strchr(ids[i], '@')) continue;
      snprintf(names[i], sizeof(names[i]), "iODroid %s", ios[k].name);
      snprintf(ids[count], sizeof(ids[count]), "%s", ios[k].id);
      snprintf(names[count], sizeof(names[count]), "iOS %s", ios[k].name);
      visuals[count] = visuals[i];
      bikes[count] = bikes[regular];
      bikes[count].game_type = BR_IOS_TYPE + ios[k].type;
      bikes[count].time_scale = ios[k].time_scale;
      bikes[count].gravity.y *= ios[k].gravity;
      bikes[count].id = ids[count];
      bikes[count].name = names[count];
      ++count;
      break;
    }
  return count;
}

/* Reads bikes.txt and puts its bikes in use; without one, the built-in table is used. */
static void load_bikes(const ft_engine_api *engine) {
  br_bikes_set(NULL, 0);
  g_builtin_list = false;
  g_builtin_n = 0;
  g_visual_count = 0;
  for (int i = 0; i < 17; ++i) g_visuals[i] = kBuiltinVisuals[i];
  g_visual_count = 17;
  if (!engine || !engine->resolve_data_path || !engine->read_file) return;
  char path[1024];
  engine->resolve_data_path("bikes.txt", path, sizeof(path));
  void *data = NULL;
  size_t size = 0;
  if (!engine->read_file(path, &data, &size) || !data) return;
  char *text = (char *)malloc(size + 1);
  br_bike_params *bikes = (br_bike_params *)calloc(BR_MAX_BIKES, sizeof(*bikes));
  char(*ids)[64] = calloc(BR_MAX_BIKES, 64);
  char(*names)[128] = calloc(BR_MAX_BIKES, 128);
  static br_bike_visual visuals[BR_MAX_BIKES];
  int32_t count = 0;
  if (text && bikes && ids && names) {
    memcpy(text, data, size);
    text[size] = '\0';
    char *line = text, *next;
    if (strncmp(line, "BRBIKES 1", 9) == 0) {
      for (line = strchr(line, '\n'); line && *line && count < BR_MAX_BIKES; line = next) {
        if (*line == '\n') ++line;
        next = strchr(line, '\n');
        if (next) *next = '\0';
        char *cr = strchr(line, '\r');
        if (cr) *cr = '\0';
        if (*line && parse_bike_line(line, &bikes[count], &visuals[count], ids[count], sizeof(ids[0]), names[count], sizeof(names[0])))
          count++;
        if (next) *next = '\n';
      }
    }
  }
  if (count > 0) {
    count = add_ios_bikes(bikes, visuals, ids, names, count);
    br_bikes_set(bikes, count); /* copies the names */
    memcpy(g_visuals, visuals, sizeof(visuals[0]) * (size_t)count);
    g_visual_count = count;
  }
  free(names);
  free(ids);
  free(bikes);
  free(text);
  engine->free_file_data(data);
}

#ifdef BR_HAS_FFMPEG
/* Decodes an image file to RGBA by its content, not its name: WebP through FFmpeg, PNG and JPEG
 * through stb_image (mods ship PNG data in files named .webp, which Android accepts). */
static bool decode_webp(const uint8_t *bytes, size_t size, uint8_t **pixels, uint32_t *width, uint32_t *height) {
  if (!bytes || !size || size > INT_MAX) return false;
  const bool is_webp = size >= 12 && memcmp(bytes, "RIFF", 4) == 0 && memcmp(bytes + 8, "WEBP", 4) == 0;
  if (!is_webp) {
    int w = 0, h = 0, channels = 0;
    stbi_uc *rgba = stbi_load_from_memory(bytes, (int)size, &w, &h, &channels, 4);
    if (!rgba || w <= 0 || h <= 0) {
      if (rgba) stbi_image_free(rgba);
      return false;
    }
    /* callers free with free(): hand back a malloc'd copy */
    const size_t n = (size_t)w * (size_t)h * 4u;
    *pixels = (uint8_t *)malloc(n);
    if (*pixels) memcpy(*pixels, rgba, n);
    stbi_image_free(rgba);
    if (!*pixels) return false;
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    return true;
  }
  const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_WEBP);
  AVCodecContext *ctx = codec ? avcodec_alloc_context3(codec) : NULL;
  AVPacket *packet = av_packet_alloc();
  AVFrame *frame = av_frame_alloc();
  bool ok = false;
  if (ctx && packet && frame && avcodec_open2(ctx, codec, NULL) >= 0 && av_new_packet(packet, (int)size) >= 0) {
    memcpy(packet->data, bytes, size);
    if (avcodec_send_packet(ctx, packet) >= 0 && avcodec_receive_frame(ctx, frame) >= 0 && frame->width > 0 && frame->height > 0) {
      const int w = frame->width, h = frame->height;
      /* swscale writes whole blocks of pixels, past the end of a row that is not a multiple of them */
      const size_t row = (size_t)w * 4u, padded = (((size_t)w + 31u) & ~(size_t)31u) * 4u;
      uint8_t *rgba = (uint8_t *)malloc(padded * (size_t)h + 64u);
      struct SwsContext *sws = rgba ? sws_getContext(w, h, (enum AVPixelFormat)frame->format, w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL) : NULL;
      if (sws) {
        uint8_t *dst[] = {rgba, NULL, NULL, NULL};
        int stride[] = {(int)padded, 0, 0, 0};
        if (sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize, 0, h, dst, stride) == h) {
          for (int y = 1; y < h; ++y) memmove(rgba + (size_t)y * row, rgba + (size_t)y * padded, row);
          *pixels = rgba;
          *width = (uint32_t)w;
          *height = (uint32_t)h;
          ok = true;
        } else free(rgba);
        sws_freeContext(sws);
      } else free(rgba);
    }
  }
  av_frame_free(&frame);
  av_packet_free(&packet);
  avcodec_free_context(&ctx);
  return ok;
}
#endif

/* Reads one body drawing from bike_assets/: the top left crop_w by crop_h of it, in fractions of the picture
 * or, for `in_pixels`, in pixels. */
static void body_sprite_load(const ft_engine_api *engine, br_bike_sprite *sprite, const char *file, float crop_w, float crop_h,
                             bool in_pixels) {
  if (sprite->state) return;
  sprite->state = -1;
#ifdef BR_HAS_FFMPEG
  if (!engine->resolve_data_path || !engine->read_file || !engine->texture_create || !engine->atlas_create) return;
  if (!file[0]) return;
  char relative[96], path[1024];
  snprintf(relative, sizeof(relative), "bike_assets/%s", file);
  engine->resolve_data_path(relative, path, sizeof(path));
  void *source = NULL;
  size_t source_size = 0;
  if (!engine->read_file(path, &source, &source_size) || !source) return;
  uint8_t *pixels = NULL;
  uint32_t width = 0, height = 0;
  const bool decoded = decode_webp((const uint8_t *)source, source_size, &pixels, &width, &height);
  engine->free_file_data(source);
  if (!decoded) return;
  ft_texture_desc td = {sizeof(td), pixels, width, height, 1, FT_TEXTURE_RGBA8, true, true, false};
  sprite->texture = engine->texture_create(&td);
  free(pixels);
  if (!sprite->texture) return;
  sprite->art_size = width;
  ft_sprite_rect rect = {0, 0, (uint32_t)(in_pixels ? crop_w : width * crop_w), (uint32_t)(in_pixels ? crop_h : height * crop_h)};
  if (in_pixels && rect.w > width) rect.w = width;
  if (in_pixels && rect.h > height) rect.h = height;
  ft_atlas_desc ad = {sizeof(ad), sprite->texture, &rect, 1, 1024}; /* one draw per bike with this art */
  sprite->atlas = engine->atlas_create(&ad);
  if (!sprite->atlas) {
    if (engine->texture_destroy) engine->texture_destroy(sprite->texture);
    sprite->texture = NULL;
    return;
  }
  sprite->width = rect.w;
  sprite->height = rect.h;
  sprite->state = 1;
#else
  (void)file, (void)crop_w, (void)crop_h, (void)in_pixels;
#endif
}

static void bike_sprite_load(const ft_engine_api *engine, int32_t bike) {
  if (!engine || bike < 0 || bike >= (int32_t)(sizeof(g_bike_sprites) / sizeof(g_bike_sprites[0]))) return;
  body_sprite_load(engine, &g_bike_sprites[bike], bike_sprite_file(bike), bike_visual(bike)->crop_w, bike_visual(bike)->crop_h, false);
}

/* A style's art, NULL when there is none (an import from before 8.34.2). */
static const br_bike_sprite *style_sprite(const ft_engine_api *engine, int index) {
  if (!engine || index < 0 || index >= BR_STYLE_COUNT) return NULL;
  br_bike_sprite *sprite = &g_style_sprites[index];
  body_sprite_load(engine, sprite, kBikeStyles[index].file, kBikeStyles[index].crop_w, kBikeStyles[index].crop_h, true);
  return sprite->state == 1 ? sprite : NULL;
}

/* Whether a style's art is there, without loading it. */
static bool style_has_art(const ft_engine_api *engine, int index) {
  if (index < 0 || index >= BR_STYLE_COUNT || !engine->resolve_data_path) return false;
  if (!g_style_files[index]) {
    char relative[96], path[1024];
    snprintf(relative, sizeof(relative), "bike_assets/%s", kBikeStyles[index].file);
    engine->resolve_data_path(relative, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    g_style_files[index] = f ? 1 : -1;
  }
  return g_style_files[index] > 0;
}

/* The shared wheel's three drawings in a world atlas: e0.v, e0.w, e0.x. */
static const float kWheelCrop[3][4] = {{.95654297f, .32763672f, .98583984f, .3569336f},
                                       {.95654297f, .35888672f, .98583984f, .3876953f},
                                       {.95703125f, .39160156f, .98535156f, .41992188f}};

static void wheel_sprite_load(const ft_engine_api *engine, int index) {
  if (!engine || index < 0 || index >= BR_MAX_WHEELS || !g_wheel_files[index][0]) return;
  br_bike_sprite *sprite = &g_wheel_sprites[index];
  if (sprite->state) return;
  sprite->state = -1;
#ifdef BR_HAS_FFMPEG
  char relative[96], path[1024];
  snprintf(relative, sizeof(relative), "bike_assets/%s", g_wheel_files[index]);
  engine->resolve_data_path(relative, path, sizeof(path));
  void *source = NULL; size_t source_size = 0;
  if (!engine->read_file(path, &source, &source_size) || !source) return;
  uint8_t *pixels = NULL; uint32_t width = 0, height = 0;
  const bool decoded = decode_webp((const uint8_t *)source, source_size, &pixels, &width, &height);
  engine->free_file_data(source);
  if (!decoded) return;
  ft_texture_desc td = {sizeof(td), pixels, width, height, 1, FT_TEXTURE_RGBA8, true, true, false};
  sprite->texture = engine->texture_create(&td); free(pixels);
  if (!sprite->texture) return;
  ft_sprite_rect rects[3];
  uint32_t rect_count = 1;
  if (index == 0) {
    rect_count = 3;
    for (uint32_t i = 0; i < rect_count; ++i)
      rects[i] = (ft_sprite_rect){(uint32_t)(width*kWheelCrop[i][0]), (uint32_t)(height*kWheelCrop[i][1]),
                                  (uint32_t)(width*(kWheelCrop[i][2]-kWheelCrop[i][0])), (uint32_t)(height*(kWheelCrop[i][3]-kWheelCrop[i][1]))};
  } else rects[0] = (ft_sprite_rect){0, 0, width, height};
  ft_atlas_desc ad = {sizeof(ad), sprite->texture, rects, rect_count, 2048};
  sprite->atlas = engine->atlas_create(&ad);
  if (!sprite->atlas) { if (engine->texture_destroy) engine->texture_destroy(sprite->texture); sprite->texture = NULL; return; }
  sprite->width = rects[0].w; sprite->height = rects[0].h; sprite->state = 1;
#endif
}

static int map_atlas_for_world(int world) {
  if (world >= 1 && world <= 12) return (world - 1) % 6;
  switch (world) {
    case 13: case 14: case 15: case 18: case 20: return MAP_ATLAS_HOLIDAY;
    case 16: return MAP_ATLAS_HALLOWEEN;
    case 17: case 26: return MAP_ATLAS_THANKSGIVING;
    case 19: return MAP_ATLAS_EASTER;
    case 21: return MAP_ATLAS_SUPERBOWL;
    case 22: return MAP_ATLAS_JULY;
    case 23: return MAP_ATLAS_CHRISTMAS;
    case 24: return MAP_ATLAS_DEFAULT_1;
    case 25: return MAP_ATLAS_DEFAULT_2;
    case 27: return 2; /* Dunes 3 (Bike Race Plus): the Dunes art, as Plus's world list gives it */
    case 1000: return MAP_ATLAS_SPEED; /* Rainbow Speed (iOS) */
    case 1001: return MAP_ATLAS_MOON;  /* Moon Gravity (iOS) */
    default: return -1;
  }
}

/* A map atlas's sprites: 0-2 the background layers (Ca.e0.b far, e0.a near, e0.c sky), 3 the track
 * edge, 4-6 the shared wheel, then the finish pole and its flag's frames. */
enum { MAP_SPRITE_FAR = 0, MAP_SPRITE_NEAR = 1, MAP_SPRITE_SKY = 2, MAP_SPRITE_POLE = 7, MAP_SPRITE_FLAG = 8,
       MAP_SPRITE_COUNT = 16 };
static const float kFlagCrop[1 + 8][4] = {
    {.9868164f, .32763672f, .99853516f, .42529297f},  /* pole, as it looks: knob up */
    {.9536133f, .08544922f, .9995117f, .114746094f},  {.9536133f, .115722656f, .9995117f, .14501953f},
    {.9536133f, .1459961f, .9995117f, .17529297f},    {.9536133f, .17626953f, .9995117f, .2055664f},
    {.9536133f, .20654297f, .9995117f, .23583984f},   {.9536133f, .2368164f, .9995117f, .26611328f},
    {.9536133f, .26708984f, .9995117f, .29638672f},   {.9536133f, .29736328f, .9995117f, .32666016f},
};

static void map_atlas_load(const ft_engine_api *engine, int index) {
  if (!engine || index < 0 || index >= MAP_ATLAS_COUNT) return;
  br_bike_sprite *sprite = &g_map_atlases[index];
  if (sprite->state) return;
  sprite->state = -1;
#ifdef BR_HAS_FFMPEG
  if (!engine->resolve_data_path || !engine->read_file || !engine->texture_create || !engine->atlas_create) return;
  char relative[96], path[1024];
  snprintf(relative, sizeof(relative), "bike_assets/%s", kMapAtlasFiles[index]);
  engine->resolve_data_path(relative, path, sizeof(path));
  void *source = NULL; size_t source_size = 0;
  if (!engine->read_file(path, &source, &source_size) || !source) return;
  uint8_t *pixels = NULL; uint32_t width = 0, height = 0;
  const bool decoded = decode_webp((const uint8_t *)source, source_size, &pixels, &width, &height);
  engine->free_file_data(source);
  if (!decoded) return;
  /* Android's ic.c.g loads these atlases with GL_LINEAR and no mip levels. */
  ft_texture_desc td = {sizeof(td), pixels, width, height, 1, FT_TEXTURE_RGBA8, false, true, false};
  sprite->texture = engine->texture_create(&td); free(pixels);
  if (!sprite->texture) return;
  static const float crop[4][4] = {
      {.001953125f, .0009765625f, .8979492f, .31347656f}, /* distant background */
      {.001953125f, .31445312f, .8979492f, .62695312f},  /* middle background */
      {.0014648438f, .6279297f, .47021484f, .9404297f},  /* foreground background */
      {.2915039f, .95458984f, .48779297f, .9741211f},   /* repeating track edge */
  };
  ft_sprite_rect rects[MAP_SPRITE_COUNT];
  for (uint32_t i = 0; i < 4; ++i)
    rects[i] = (ft_sprite_rect){(uint32_t)(width * crop[i][0]), (uint32_t)(height * crop[i][1]),
                                (uint32_t)(width * (crop[i][2] - crop[i][0])),
                                (uint32_t)(height * (crop[i][3] - crop[i][1]))};
  /* The shared wheel's drawings (e0.v, e0.w, e0.x): C0064y takes the wheels from the world's own
   * atlas, the one the level is drawn with, not from the first world's. */
  for (uint32_t i = 0; i < 3; ++i)
    rects[4 + i] = (ft_sprite_rect){(uint32_t)(width * kWheelCrop[i][0]), (uint32_t)(height * kWheelCrop[i][1]),
                                    (uint32_t)(width * (kWheelCrop[i][2] - kWheelCrop[i][0])),
                                    (uint32_t)(height * (kWheelCrop[i][3] - kWheelCrop[i][1]))};
  /* The finish pole (e0.l, stored upside down in Ca.e0: its top edge is the pole's foot) and the
   * eight frames of the waving flag (e0.d .. e0.k). */
  for (uint32_t i = 0; i < 1 + 8; ++i)
    rects[MAP_SPRITE_POLE + i] = (ft_sprite_rect){(uint32_t)(width * kFlagCrop[i][0]), (uint32_t)(height * kFlagCrop[i][1]),
                                                  (uint32_t)(width * (kFlagCrop[i][2] - kFlagCrop[i][0])),
                                                  (uint32_t)(height * (kFlagCrop[i][3] - kFlagCrop[i][1]))};
  ft_atlas_desc ad = {sizeof(ad), sprite->texture, rects, MAP_SPRITE_COUNT, 4096};
  sprite->atlas = engine->atlas_create(&ad);
  if (!sprite->atlas) { if (engine->texture_destroy) engine->texture_destroy(sprite->texture); sprite->texture = NULL; return; }
  sprite->width = width; sprite->height = height; sprite->state = 1;
#endif
}

static void track_texture_load(const ft_engine_api *engine, int world) {
  if (!engine || world < 1) return;
  const int index=(world-1)%6;
  br_bike_sprite *sprite=&g_track_textures[index];
  if(sprite->state) return;
  sprite->state=-1;
#ifdef BR_HAS_FFMPEG
  if(!engine->resolve_data_path||!engine->read_file||!engine->texture_create) return;
  char relative[96],path[1024];
  snprintf(relative,sizeof(relative),"bike_assets/%s",kTrackTextureFiles[index]);
  engine->resolve_data_path(relative,path,sizeof(path));
  void *source=NULL;size_t source_size=0;
  if(!engine->read_file(path,&source,&source_size)||!source) return;
  uint8_t *pixels=NULL;uint32_t width=0,height=0;
  const bool decoded=decode_webp((const uint8_t *)source,source_size,&pixels,&width,&height);
  engine->free_file_data(source);
  if(!decoded) return;
  ft_texture_desc td={sizeof(td),pixels,width,height,1,FT_TEXTURE_RGBA8,true,true,true};
  sprite->texture=engine->texture_create(&td);free(pixels);
  if(sprite->texture){sprite->width=width;sprite->height=height;sprite->state=1;}
#endif
}

/* C0064y sizes every wheel 0.2 wide, its height from the art's proportions, and K.a turns it by the
 * wheel mass's own angle (degrees, the same sense as the body's). */
static void draw_wheel_sprite(const ft_engine_api *api, const ft_level *L, int index, int style, br_vec position,
                              float angle, float opacity) {
  if (!api->draw_sprites) return;
  const float rotation = angle * .01745329252f;
  if (index == 0 && style >= 0 && style < 3) {
    const int atlas_index = map_atlas_for_world(L && L->world > 0 ? L->world : 1);
    if (atlas_index >= 0) {
      map_atlas_load(api, atlas_index);
      const br_bike_sprite *atlas = &g_map_atlases[atlas_index];
      if (atlas->atlas) {
        const float *c = kWheelCrop[style];
        const ft_sprite_draw draw = {to_view(L, position), {.2f, .2f * (c[3] - c[1]) / (c[2] - c[0])}, rotation,
                                     (uint32_t)(4 + style), {1.f, 1.f, 1.f, opacity}, {1.f, 1.f}};
        api->draw_sprites(atlas->atlas, 4.9f, &draw, 1);
        return;
      }
    }
  }
  wheel_sprite_load(api, index);
  const br_bike_sprite *sprite = &g_wheel_sprites[index];
  if (!sprite->atlas || !sprite->width || !sprite->height) return;
  const ft_sprite_draw draw = {to_view(L, position), {.2f, .2f * (float)sprite->height / (float)sprite->width}, rotation,
                               index == 0 ? (uint32_t)style : 0u, {1.f, 1.f, 1.f, opacity}, {1.f, 1.f}};
  api->draw_sprites(sprite->atlas, 4.9f, &draw, 1);
}

/* A pipeline for ft_vertex meshes with one texture, from shaders/<name>.vert.spv and .frag.spv; NULL if it fails. */
static ft_pipeline *mesh_pipeline_load(const ft_engine_api *api, const char *name) {
  if (!api || !api->resolve_data_path || !api->read_file || !api->pipeline_create) return NULL;
  char relative[64], vert_path[1024], frag_path[1024], msg[160];
  snprintf(relative, sizeof(relative), "shaders/%s.vert.spv", name);
  api->resolve_data_path(relative, vert_path, sizeof(vert_path));
  snprintf(relative, sizeof(relative), "shaders/%s.frag.spv", name);
  api->resolve_data_path(relative, frag_path, sizeof(frag_path));
  void *vert = NULL, *frag = NULL;
  size_t vert_size = 0, frag_size = 0;
  if (!api->read_file(vert_path, &vert, &vert_size) || !api->read_file(frag_path, &frag, &frag_size)) {
    api->free_file_data(vert);
    api->free_file_data(frag);
    snprintf(msg, sizeof(msg), "Could not read the %s shaders (data/games/bikerace/shaders): that art is off.", name);
    if (api->log) api->log(FT_LOG_ERROR, "BikeRace", msg);
    return NULL;
  }
  const ft_vertex_attr attrs[] = {{0, offsetof(ft_vertex, pos), FT_VERTEX_FLOAT2},
                                  {1, offsetof(ft_vertex, color), FT_VERTEX_FLOAT3},
                                  {2, offsetof(ft_vertex, uv), FT_VERTEX_FLOAT2}};
  const ft_pipeline_desc desc = {.struct_size = sizeof(desc), .vertex_spirv = vert, .vertex_spirv_size = vert_size,
                                 .fragment_spirv = frag, .fragment_spirv_size = frag_size, .instance_attrs = attrs,
                                 .instance_attr_count = 3, .instance_stride = 0, .texture_count = 1, .alpha_blend = true};
  ft_pipeline *pipeline = api->pipeline_create(&desc);
  api->free_file_data(vert);
  api->free_file_data(frag);
  snprintf(msg, sizeof(msg), "Could not create the %s pipeline: that art is off.", name);
  if (!pipeline && api->log) api->log(FT_LOG_ERROR, "BikeRace", msg);
  return pipeline;
}

/* ---- the Bike Race Offline mod's Magnet, Monster and Plane art --------------------------------------
 * In <data dir>/offline_assets/, written by tools/offline_art.py from the mod's folder: its own pictures,
 * and the parts it paints at run time (the monster's tire, shock piston and coil, the plane's tire). A
 * folder of its own, so removing or reimporting the APKs leaves it. Missing art: the Regular bike's. */
enum { OFF_MAGNET_BODY, OFF_MAGNET_WHEEL, OFF_MONSTER_BODY, OFF_MONSTER_TIRE, OFF_MONSTER_PISTON, OFF_MONSTER_HOUSING,
       OFF_PLANE_BODY, OFF_PLANE_TIRE, OFF_PMP_BODY, OFF_PMGP_BODY, OFF_PHASE_BODY, OFF_PHASE_WHEEL, OFF_ART_COUNT };
static const char *const kOfflineArtFiles[OFF_ART_COUNT] = {
    "magnet_body.png", "magnet_wheel.png", "monster-bike-body.png", "monster_tire.png", "monster_piston.png",
    "monster_housing.png", "plane-bike-body.png", "plane_tire.png", "phase-monster-plane-body.png", "phase-magnet-plane-body.png",
    /* Bike Race Deluxe's Phase Bike; adding its APK brings them too (import_phase_art) */
    "phase_body.png", "phase_wheel.png"};
static br_bike_sprite g_offline_art[OFF_ART_COUNT];

static void offline_art_load(const ft_engine_api *engine, int index) {
  if (!engine || index < 0 || index >= OFF_ART_COUNT) return;
  br_bike_sprite *sprite = &g_offline_art[index];
  if (sprite->state) return;
  sprite->state = -1;
#ifdef BR_HAS_FFMPEG
  if (!engine->resolve_data_path || !engine->read_file || !engine->texture_create || !engine->atlas_create) return;
  char relative[96], path[1024];
  snprintf(relative, sizeof(relative), "offline_assets/%s", kOfflineArtFiles[index]);
  engine->resolve_data_path(relative, path, sizeof(path));
  void *source = NULL;
  size_t source_size = 0;
  if (!engine->read_file(path, &source, &source_size) || !source) return;
  uint8_t *pixels = NULL;
  uint32_t width = 0, height = 0;
  const bool decoded = decode_webp((const uint8_t *)source, source_size, &pixels, &width, &height);
  engine->free_file_data(source);
  if (!decoded) return;
  ft_texture_desc td = {sizeof(td), pixels, width, height, 1, FT_TEXTURE_RGBA8, true, true, false};
  sprite->texture = engine->texture_create(&td);
  free(pixels);
  if (!sprite->texture) return;
  /* the magnet body stands in for the game's bike texture, so the Regular bike's crop (e0.J) applies */
  ft_sprite_rect rect = {0, 0, width, height};
  if (index == OFF_MAGNET_BODY) rect = (ft_sprite_rect){0, 0, (uint32_t)(width * .7890625f), (uint32_t)(height * .6640625f)};
  ft_atlas_desc ad = {sizeof(ad), sprite->texture, &rect, 1, 8};
  sprite->atlas = engine->atlas_create(&ad);
  if (!sprite->atlas) {
    if (engine->texture_destroy) engine->texture_destroy(sprite->texture);
    sprite->texture = NULL;
    return;
  }
  sprite->width = rect.w;
  sprite->height = rect.h;
  sprite->state = 1;
#endif
}

static bool offline_art_ready(const ft_engine_api *engine, const int *arts, int n) {
  for (int i = 0; i < n; ++i) {
    offline_art_load(engine, arts[i]);
    if (g_offline_art[arts[i]].state != 1) return false;
  }
  return true;
}

/* ---- level pack pictures (from the game's cards on its world screen) ---- */

typedef struct pack_picture {
  const char *file; /* the card, in bike_assets/ */
  float x, y, w;    /* the part of its photo shown, clear of the tyre marks: left, top and width, of the photo's size */
  int state;        /* 0 not read, 1 ready, -1 not there */
  ft_texture *texture;
  uint64_t texture_id;
} pack_picture;

#define CARD(name, left, top, width) {.file = name, .x = left, .y = top, .w = width}
static pack_picture g_pack_pictures[] = {
    CARD("world_01_default.webp", .02f, .35f, .96f),
    CARD("world_02_default.webp", .02f, .30f, .92f),
    CARD("world_03_default.webp", .02f, .30f, .96f),
    CARD("world_04_default.webp", .02f, .42f, .80f),
    CARD("world_05_default.webp", .02f, .30f, .78f),
    CARD("world_06_default.webp", .10f, .28f, .88f),
    CARD("world_holiday_default.webp", .02f, .30f, .90f),
    CARD("world_special_tracks_default.webp", .02f, .30f, .96f),
    CARD("world_halloween_default.webp", .02f, .23f, .96f),
    CARD("world_thanksgiving_default.webp", .02f, .24f, .96f),
    CARD("world_easter_default.webp", .02f, .39f, .94f),
    CARD("world_bikebowl_default.webp", .02f, .30f, .96f),
    CARD("world_julyfourth_default.webp", .22f, .12f, .76f),
    CARD("christmas_level_card_default.webp", .16f, .24f, .82f),
};
#undef CARD

/* The photo on a card, which is tilted: its corners, in the card's texture coordinates. The same on all. */
static const ImVec2_c kPhotoTL = {24.f / 378.f, 66.5f / 426.f}, kPhotoTR = {304.f / 378.f, 19.f / 426.f},
                      kPhotoBL = {66.5f / 378.f, 318.5f / 426.f};
#define PACK_PHOTO_SHAPE (284.f / 255.6f) /* width / height */

/* A world's picture. Later editions of a pack share the first one's, as in the game (Ea.P2's table in 8.33.0).
 * NULL for the iOS worlds. */
static pack_picture *pack_picture_for(int world) {
  static const int8_t index[] = {0, 1, 2, 3, 4, 5, 0, 1, 2, 3, 4, 5, 6, 6, 7, 8, 9, 6, 10, 6, 11, 12, 13, 0, 1, 9, 2};
  return world >= 1 && world <= (int)sizeof(index) ? &g_pack_pictures[index[world - 1]] : NULL;
}

static void pack_picture_load(const ft_engine_api *engine, pack_picture *picture) {
  picture->state = -1;
#ifdef BR_HAS_FFMPEG
  if (!engine->resolve_data_path || !engine->read_file || !engine->texture_create || !engine->imgui_texture_id) return;
  char relative[96], path[1024];
  snprintf(relative, sizeof(relative), "bike_assets/%s", picture->file);
  engine->resolve_data_path(relative, path, sizeof(path));
  void *source = NULL;
  size_t source_size = 0;
  if (!engine->read_file(path, &source, &source_size) || !source) return;
  uint8_t *pixels = NULL;
  uint32_t width = 0, height = 0;
  const bool decoded = decode_webp((const uint8_t *)source, source_size, &pixels, &width, &height);
  engine->free_file_data(source);
  if (!decoded) return;
  ft_texture_desc td = {sizeof(td), pixels, width, height, 1, FT_TEXTURE_RGBA8, true, true, false};
  picture->texture = engine->texture_create(&td);
  free(pixels);
  if (!picture->texture) return;
  picture->texture_id = engine->imgui_texture_id(picture->texture);
  if (picture->texture_id) picture->state = 1;
#else
  (void)engine;
#endif
}

static void pack_pictures_destroy(const ft_engine_api *engine) {
  for (size_t i = 0; i < sizeof(g_pack_pictures) / sizeof(g_pack_pictures[0]); ++i) {
    pack_picture *picture = &g_pack_pictures[i];
    if (picture->texture_id && engine->imgui_texture_release) engine->imgui_texture_release(picture->texture_id);
    if (picture->texture && engine->texture_destroy) engine->texture_destroy(picture->texture);
    picture->state = 0;
    picture->texture = NULL;
    picture->texture_id = 0;
  }
}

/* Bike art shown in a panel: the ids it has there, kept until the art is let go. */
static struct {
  ft_texture *texture;
  uint64_t id;
} g_panel_textures[256];
static int g_panel_texture_count;

static uint64_t panel_texture(const ft_engine_api *engine, ft_texture *texture) {
  for (int i = 0; i < g_panel_texture_count; ++i)
    if (g_panel_textures[i].texture == texture) return g_panel_textures[i].id;
  if (!texture || !engine->imgui_texture_id || g_panel_texture_count == (int)(sizeof(g_panel_textures) / sizeof(g_panel_textures[0]))) return 0;
  g_panel_textures[g_panel_texture_count].texture = texture;
  return g_panel_textures[g_panel_texture_count++].id = engine->imgui_texture_id(texture);
}

static void bike_sprites_destroy(const ft_engine_api *engine) {
  if (!engine) return;
  for (int i = 0; i < g_panel_texture_count; ++i)
    if (g_panel_textures[i].id && engine->imgui_texture_release) engine->imgui_texture_release(g_panel_textures[i].id);
  g_panel_texture_count = 0;
  pack_pictures_destroy(engine);
  for (size_t i = 0; i < sizeof(g_offline_art) / sizeof(g_offline_art[0]); ++i) {
    if (g_offline_art[i].atlas && engine->atlas_destroy) engine->atlas_destroy(g_offline_art[i].atlas);
    if (g_offline_art[i].texture && engine->texture_destroy) engine->texture_destroy(g_offline_art[i].texture);
    memset(&g_offline_art[i], 0, sizeof(g_offline_art[i]));
  }
  for (size_t i = 0; i < sizeof(g_bike_sprites) / sizeof(g_bike_sprites[0]); ++i) {
    if (g_bike_sprites[i].atlas && engine->atlas_destroy) engine->atlas_destroy(g_bike_sprites[i].atlas);
    if (g_bike_sprites[i].texture && engine->texture_destroy) engine->texture_destroy(g_bike_sprites[i].texture);
    memset(&g_bike_sprites[i], 0, sizeof(g_bike_sprites[i]));
  }
  for (int i = 0; i < BR_STYLE_COUNT; ++i) {
    if (g_style_sprites[i].atlas && engine->atlas_destroy) engine->atlas_destroy(g_style_sprites[i].atlas);
    if (g_style_sprites[i].texture && engine->texture_destroy) engine->texture_destroy(g_style_sprites[i].texture);
    memset(&g_style_sprites[i], 0, sizeof(g_style_sprites[i]));
    g_style_files[i] = 0;
  }
  for (size_t i = 0; i < sizeof(g_wheel_sprites) / sizeof(g_wheel_sprites[0]); ++i) {
    if (g_wheel_sprites[i].atlas && engine->atlas_destroy) engine->atlas_destroy(g_wheel_sprites[i].atlas);
    if (g_wheel_sprites[i].texture && engine->texture_destroy) engine->texture_destroy(g_wheel_sprites[i].texture);
    memset(&g_wheel_sprites[i], 0, sizeof(g_wheel_sprites[i]));
    if (i > 0) g_wheel_files[i][0] = 0; /* the bikes' own wheels are looked up again */
  }
  for (size_t i = 0; i < sizeof(g_map_atlases) / sizeof(g_map_atlases[0]); ++i) {
    if (g_map_atlases[i].atlas && engine->atlas_destroy) engine->atlas_destroy(g_map_atlases[i].atlas);
    if (g_map_atlases[i].texture && engine->texture_destroy) engine->texture_destroy(g_map_atlases[i].texture);
    memset(&g_map_atlases[i], 0, sizeof(g_map_atlases[i]));
  }
  for (size_t i = 0; i < sizeof(g_track_textures) / sizeof(g_track_textures[0]); ++i) {
    if (g_track_textures[i].texture && engine->texture_destroy) engine->texture_destroy(g_track_textures[i].texture);
    memset(&g_track_textures[i],0,sizeof(g_track_textures[i]));
  }
}

static void note_data_dir(const ft_engine_api *engine) {
  if (g_data_dir[0] || !engine) return;
  char path[1024];
  engine->resolve_data_path("tracks", path, sizeof(path));
  snprintf(g_data_dir, sizeof(g_data_dir), "%s", path);
  char *slash = strrchr(g_data_dir, '/');
  char *backslash = strrchr(g_data_dir, '\\');
  if (backslash && (!slash || backslash > slash)) slash = backslash;
  if (slash) *slash = '\0';
}

static void load_index(const ft_engine_api *engine) {
  note_data_dir(engine);
  if (g_index_count >= 0 || !engine) return;
  g_index_count = 0;
  load_bikes(engine); /* the import writes bikes.txt next to the tracks */
  load_apk_version(engine);
  /* index.txt is the APK import's list; extra_index.txt lists worlds from elsewhere (world 27 from Bike
   * Race Plus, see tools/plus_world.py), which a re-import leaves alone. A world the APK has too is the
   * APK's: its extra entries are skipped. */
  static const char *const lists[] = {"tracks/index.txt", "tracks/extra_index.txt"};
  for (size_t li = 0; li < sizeof(lists) / sizeof(lists[0]); ++li) {
    char path[1024];
    engine->resolve_data_path(lists[li], path, sizeof(path));
    void *data = NULL;
    size_t size = 0;
    if (!engine->read_file(path, &data, &size) || !data) continue;
    char *text = (char *)malloc(size + 1);
    if (text) {
      memcpy(text, data, size);
      text[size] = '\0';
      for (char *line = text, *next; line && *line && g_index_count < BR_MAX_LEVELS; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = '\0';
        index_entry e = {0};
        if (sscanf(line, "%d\t%d\t%47s\t%d", &e.world, &e.level, e.file, &e.segs) < 3) continue;
        bool listed = false;
        for (int i = 0; i < g_index_count && !listed; ++i) listed = g_index[i].world == e.world && g_index[i].level == e.level;
        if (!listed) g_index[g_index_count++] = e;
      }
      free(text);
    }
    engine->free_file_data(data);
  }
}

/* ---- coordinates ------------------------------------------------------------- */

static ft_vec2 to_view(const ft_level *level, br_vec v) {
  if (!level) return (ft_vec2){v.x, -v.y};
  return (ft_vec2){v.x - level->origin.x, level->origin.y - v.y};
}

static ft_vec2 vel_to_view(br_vec v) { return (ft_vec2){v.x, -v.y}; }

static br_vec lerp(br_vec a, br_vec b, float t) { return (br_vec){a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t}; }

/* The time the game shows for a finish on `tick`: its race clock starts at the first physics step
 * (Ab/a.h sets the start mark there), so that step is 0 s and the finish is tick - 1 frames later. */
static int32_t game_time_ticks(int32_t tick) { return tick > 0 ? tick - 1 : 0; }

static void format_time(int32_t ticks, char *out, size_t size) {
  const double seconds = (double)ticks / BR_TICKS_PER_SECOND;
  snprintf(out, size, "%d:%06.3f", (int)(seconds / 60.0), fmod(seconds, 60.0));
}

static const char *state_name(br_state s) {
  switch (s) {
  case BR_STATE_THROTTLE: return "throttle";
  case BR_STATE_BRAKE: return "brake";
  case BR_STATE_COAST: return "coast";
  case BR_STATE_CRASHED: return "crashed";
  default: return "-";
  }
}

/* ---- follow camera (the game's framing rules) -------------------------------- */

/* Share of the game's look-ahead the follow camera uses: below 1 keeps the bike nearer the
 * centre of the screen than the game does. */
#define BR_CAMERA_LEAD_SCALE 0.6f

/* How far ahead of the bike the camera looks, per level (most levels 0.9). */
static float camera_lead_factor(const ft_level *level) {
  if (!level) return 0.9f;
  const int world = level->world, number = level->level + 1;
  if (world == 3 && number == 3) return 0.09f;
  if (world == 10) {
    switch (number) {
    case 1: case 2: case 7: return 0.29f;
    case 4: case 6: return 0.49f;
    case 5: return 0.59f;
    case 8: return 0.09f;
    default: break;
    }
  }
  return 0.9f;
}

static void body_centre(const br_bike *b, br_vec *pos, br_vec *vel) {
  br_vec p = {0.f, 0.f}, v = {0.f, 0.f};
  for (int i = 0; i < b->body_count; ++i) {
    const br_mass *m = &b->m[b->body[i]];
    p.x += m->pos.x;
    p.y += m->pos.y;
    v.x += m->vel.x;
    v.y += m->vel.y;
  }
  const float n = b->body_count > 0 ? (float)b->body_count : 1.f;
  *pos = (br_vec){p.x / n, p.y / n};
  *vel = (br_vec){v.x / n, v.y / n};
}

/* Where the camera wants to be at the current zoom; returns the wanted zoom. */
static float camera_target(const ft_world *w, br_vec *target) {
  br_vec c, v;
  body_centre(&w->bike, &c, &v);
  const float speed = sqrtf(v.x * v.x + v.y * v.y);
  const float wanted_half = 2.5f - 1.f / (speed / 6.f + 1.f); /* zooms out with speed */
  /* The game's look-ahead in x; in y the view stays level with the bike (the game instead leads
   * vertical speed and stops at the track's lowest point). */
  target->x = c.x + BR_CAMERA_LEAD_SCALE * camera_lead_factor(w->level) * w->cam_half;
  target->y = c.y;
  return wanted_half;
}

static void camera_tick(ft_world *w) {
  const float dt = 1.f / BR_TICKS_PER_SECOND;
  const float rate = 4.f; /* the game's easing rate while racing */
  br_vec target;
  const float wanted_half = camera_target(w, &target);
  w->cam_half += ((wanted_half - w->cam_half) * rate * dt) / 4.f;
  w->cam.x += (target.x - w->cam.x) * (rate * dt);
  w->cam.y = target.y; /* level with the bike, no lag */
}

/* ---- levels ------------------------------------------------------------------ */

static const char *world_name(int world);

static ft_level *level_from_bytes(const uint8_t *data, size_t size, const char *id) {
  ft_level *level = (ft_level *)calloc(1, sizeof(ft_level));
  if (!level) return NULL;
  if (!br_track_load(&level->track, data, size)) {
    free(level);
    return NULL;
  }
  br_track_prepare(&level->track);
  level->raw = (uint8_t *)malloc(size);
  if (level->raw) {
    memcpy(level->raw, data, size);
    level->raw_size = size;
  }
  const br_track *t = &level->track;
  const float lo_y = t->min.y < t->start.y ? t->min.y : t->start.y;
  const float hi_y = t->max.y > t->start.y ? t->max.y : t->start.y;
  level->origin = (br_vec){t->min.x - BR_MARGIN_X, hi_y + BR_MARGIN_Y};
  level->view_w = (t->max.x - t->min.x) + 2.f * BR_MARGIN_X;
  level->view_h = (hi_y - lo_y) + 2.f * BR_MARGIN_Y;

  snprintf(level->id, sizeof(level->id), "%s", id ? id : "file");
  level->world = level->level = -1;
  if (sscanf(level->id, BR_ID_PREFIX "w%d_l%d", &level->world, &level->level) == 2) {
    const char *world = world_name(level->world); /* the game's name, e.g. "Christmas - Level 3" */
    if (world) snprintf(level->name, sizeof(level->name), "%s - Level %d", world, level->level + 1);
    else snprintf(level->name, sizeof(level->name), "World %d - Level %d", level->world, level->level + 1);
  }
  else if (strcmp(level->id, BR_ID_PREFIX "blank") == 0) /* the blank level (level_load_blank), also from a project */
    snprintf(level->name, sizeof(level->name), "Blank level");
  else
    snprintf(level->name, sizeof(level->name), "%s", level->id);
  return level;
}

static uint32_t visual_read_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static float visual_read_be_float(const uint8_t *p) {
  const uint32_t bits = visual_read_be32(p);
  float value;
  memcpy(&value, &bits, sizeof(value));
  return value;
}

/* Fe.b.u: how far down the dirt under (x, y) goes. It stops at the highest segment running right
 * to left (the underside of a shape, drawn backwards) that lies wholly at least 0.1 below the point
 * and under it, or at -40. */
static float visual_dirt_floor(const br_track *t, int32_t skip, float x, float y) {
  float best = -40.f;
  for (int32_t i = 0; i < t->seg_count; ++i) {
    if (i == skip) continue;
    const br_seg *s = &t->segs[i];
    if (s->a.x < s->b.x) continue;
    if (fmaxf(s->a.y, s->b.y) >= y - .1f) continue;
    if (x < fminf(s->a.x, s->b.x) - .001f || x > fmaxf(s->a.x, s->b.x) + .001f) continue;
    const float dx = s->b.x - s->a.x;
    float h;
    if (fabsf(dx) < .001f) {
      if (fabsf(s->a.x - x) >= .001f) continue;
      h = fmaxf(s->a.y, s->b.y);
    } else {
      const float u = (x - s->a.x) / dx;
      if (u < -.001f || u > 1.001f) continue;
      h = (s->b.y - s->a.y) * u + s->a.y;
    }
    if (h < y - .001f && h > best + .001f) best = h;
  }
  return best;
}

/* A level without the import's .visual file (a UCL, a track opened from a file) gets the same data
 * from p015jb.a's own rules: segments start as type 1; a run of joined segments whose ends lie within
 * 1.5 of each other (a loop, a floating platform) and whose rightward segments sit above y -37 has
 * those rightward segments made type 2 (no dirt); every other rightward segment gets its dirt
 * corners c/d down to visual_dirt_floor. */
static void level_visual_compute(ft_level *level) {
  const br_track *t = &level->track;
  if (t->seg_count <= 0) return;
  br_track_visual *v = (br_track_visual *)calloc((size_t)t->seg_count, sizeof(*v));
  int32_t *run = (int32_t *)calloc((size_t)t->seg_count, sizeof(*run));
  if (!v || !run) {
    free(v);
    free(run);
    return;
  }
  for (int32_t i = 0; i < t->seg_count; ++i) {
    v[i].a = t->segs[i].a;
    v[i].b = t->segs[i].b;
    v[i].type = 1;
    run[i] = i == 0 ? 0 : run[i - 1] + (t->segs[i - 1].b.x == t->segs[i].a.x && t->segs[i - 1].b.y == t->segs[i].a.y ? 0 : 1);
  }
  for (int32_t first = 0; first < t->seg_count;) {
    int32_t last = first;
    while (last + 1 < t->seg_count && run[last + 1] == run[first]) ++last;
    const float gx = t->segs[first].a.x - t->segs[last].b.x, gy = t->segs[first].a.y - t->segs[last].b.y;
    if (gx * gx + gy * gy <= 2.25f) {
      float sum = 0.f;
      int count = 0;
      for (int32_t i = first; i <= last; ++i)
        if (t->segs[i].a.x < t->segs[i].b.x) sum += t->segs[i].a.y + t->segs[i].b.y, count += 2;
      if ((count > 0 ? sum / (float)count : 0.f) > -37.f)
        for (int32_t i = first; i <= last; ++i)
          if (t->segs[i].a.x < t->segs[i].b.x && v[i].type == 1) v[i].type = 2;
    }
    first = last + 1;
  }
  for (int32_t i = 0; i < t->seg_count; ++i) {
    if (v[i].type == 2 || v[i].type == 3 || !(v[i].a.x < v[i].b.x)) continue;
    v[i].c = (br_vec){v[i].a.x, visual_dirt_floor(t, i, v[i].a.x, v[i].a.y)};
    v[i].d = (br_vec){v[i].b.x, visual_dirt_floor(t, i, v[i].b.x, v[i].b.y)};
    v[i].dirt_side = true;
  }
  free(run);
  level->track_visual = v;
  level->track_visual_count = t->seg_count;
}

static void level_visual_read(const ft_engine_api *api, ft_level *level);

/* Copies the drawing of every line that is still exactly where it was (same ends, same direction) from
 * `old` into the level's computed one: an edited track keeps the game's art on the lines nobody moved. */
typedef struct br_visual_key {
  float k[4];
  int32_t index;
} br_visual_key;

static int visual_key_cmp(const void *a, const void *b) {
  const float *x = ((const br_visual_key *)a)->k, *y = ((const br_visual_key *)b)->k;
  for (int i = 0; i < 4; ++i)
    if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
  return 0;
}

static void level_visual_keep(ft_level *level, const br_track_visual *old, int32_t old_count) {
  const br_track *t = &level->track;
  if (!old || old_count <= 0 || !level->track_visual || level->track_visual_count != t->seg_count) return;
  br_visual_key *keys = (br_visual_key *)malloc(sizeof(*keys) * (size_t)old_count);
  if (!keys) return;
  for (int32_t i = 0; i < old_count; ++i) keys[i] = (br_visual_key){{old[i].a.x, old[i].a.y, old[i].b.x, old[i].b.y}, i};
  qsort(keys, (size_t)old_count, sizeof(*keys), visual_key_cmp);
  for (int32_t i = 0; i < t->seg_count; ++i) {
    const br_visual_key want = {{t->segs[i].a.x, t->segs[i].a.y, t->segs[i].b.x, t->segs[i].b.y}, 0};
    const br_visual_key *hit = (const br_visual_key *)bsearch(&want, keys, (size_t)old_count, sizeof(*keys), visual_key_cmp);
    if (hit) level->track_visual[i] = old[hit->index];
  }
  free(keys);
}

/* The track's drawing data: the import's .visual file, or worked out the same way without one. */
static void level_visual_load(const ft_engine_api *api, ft_level *level) {
  level_visual_read(api, level);
  if (!level->track_visual) level_visual_compute(level);
}

static void level_visual_read(const ft_engine_api *api, ft_level *level) {
  if (!api || !level || !api->resolve_data_path || !api->read_file || !api->free_file_data) return;
  int world = 0, stage = 0;
  if (sscanf(level->id, BR_ID_PREFIX "w%d_l%d", &world, &stage) != 2) return;

  char relative[128], path[1024];
  snprintf(relative, sizeof(relative), "tracks/w%d_l%d.brtrack.visual", world, stage);
  api->resolve_data_path(relative, path, sizeof(path));
  void *source = NULL;
  size_t size = 0;
  if (!api->read_file(path, &source, &size) || !source) return;

  const uint8_t *bytes = (const uint8_t *)source;
  const uint32_t count = size >= 8 && memcmp(bytes, "BRVS", 4) == 0 ? visual_read_be32(bytes + 4) : 0;
  const bool valid = count > 0 && size == 8u + (size_t)count * 36u;
  br_track_visual *visuals = valid ? (br_track_visual *)calloc(count, sizeof(*visuals)) : NULL;
  if (visuals) {
    bool aligned = true;
    for (uint32_t i = 0; i < count; ++i) {
      const uint8_t *p = bytes + 8u + (size_t)i * 36u;
      br_track_visual *v = &visuals[i];
      v->a = (br_vec){visual_read_be_float(p), visual_read_be_float(p + 4)};
      v->b = (br_vec){visual_read_be_float(p + 8), visual_read_be_float(p + 12)};
      v->c = (br_vec){visual_read_be_float(p + 16), visual_read_be_float(p + 20)};
      v->d = (br_vec){visual_read_be_float(p + 24), visual_read_be_float(p + 28)};
      v->type = (int32_t)visual_read_be32(p + 32);
      const br_seg *s = i < (uint32_t)level->track.seg_count ? &level->track.segs[i] : NULL;
      if (!s || v->a.x != s->a.x || v->a.y != s->a.y || v->b.x != s->b.x || v->b.y != s->b.y) aligned = false;
      v->dirt_side = v->type != 2 && v->type != 3 && v->a.x < v->b.x &&
                     v->c.x == v->a.x && v->d.x == v->b.x;
    }
    if (aligned && count == (uint32_t)level->track.seg_count) {
      level->track_visual = visuals;
      level->track_visual_count = (int32_t)count;
    } else {
      /* an edited game level (Track Editor): the lines still in place keep the game's art */
      level_visual_compute(level);
      level_visual_keep(level, visuals, (int32_t)count);
      free(visuals);
    }
  }
  api->free_file_data(source);
}

/* A UCL's name: "UCL zt4c0h" when its title is its share code (as on the default server), "UCL:
 * <title>" for any other title, otherwise "UCL zt4c0h" from the code it was opened by, or its id. */
static void level_name_ucl(const ft_engine_api *api, ft_level *level) {
  if (strncmp(level->id, BR_ID_PREFIX BR_UCL_ID_PREFIX, strlen(BR_ID_PREFIX BR_UCL_ID_PREFIX)) != 0) return;
  char file[1024];
  br_ucl_level_file(api, level->id + strlen(BR_ID_PREFIX), file, sizeof(file)); /* finds the cache for the title */
  const char *uid = level->id + strlen(BR_ID_PREFIX BR_UCL_ID_PREFIX);
  char title[128] = "";
  const char *t = br_ucl_title(uid);
  if (t) snprintf(title, sizeof(title), "%s", t);
  const char *code = br_ucl_code(uid);
  if (code && (!title[0] || strcmp(title, code) == 0)) snprintf(level->name, sizeof(level->name), "UCL %s", code);
  else if (title[0]) snprintf(level->name, sizeof(level->name), "UCL: %.56s", title);
  else snprintf(level->name, sizeof(level->name), "UCL %.48s", uid);
}

/* Track meshes replaced by a live edit (br_edit_set_level_track). Edits come from plugins and undo, which
 * run in the UI pass, after this frame's draw commands were recorded with the old meshes but before
 * they are submitted: destroying the meshes there freed memory the GPU then read (device lost, and the
 * next mesh upload aborted). They are destroyed at the next render call instead, once that frame has been
 * submitted; mesh_destroy waits for the GPU to finish submitted work. */
static ft_mesh **g_dead_meshes;
static int g_dead_mesh_n, g_dead_mesh_cap;

static void mesh_retire(ft_mesh *mesh) {
  if (!mesh) return;
  if (g_dead_mesh_n == g_dead_mesh_cap) {
    const int cap = g_dead_mesh_cap ? g_dead_mesh_cap * 2 : 16;
    ft_mesh **grown = (ft_mesh **)realloc(g_dead_meshes, sizeof(*grown) * (size_t)cap);
    if (!grown) return; /* kept alive (leaked) rather than freed under the GPU */
    g_dead_meshes = grown;
    g_dead_mesh_cap = cap;
  }
  g_dead_meshes[g_dead_mesh_n++] = mesh;
}

static void meshes_flush(const ft_engine_api *api) {
  if (!g_dead_mesh_n || !api || !api->mesh_destroy) return;
  for (int i = 0; i < g_dead_mesh_n; ++i) api->mesh_destroy(g_dead_meshes[i]);
  g_dead_mesh_n = 0;
}

/* The blank level: no lines at all, the start at 0,0 and the finish at 290,-5 (both can be moved in the
 * track editor). Made in memory; a project keeps its bytes, so older blank levels keep their floor. */
#define BR_BLANK_ID BR_ID_PREFIX "blank"

static void blank_put_be(uint8_t *p, float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  p[0] = (uint8_t)(u >> 24), p[1] = (uint8_t)(u >> 16), p[2] = (uint8_t)(u >> 8), p[3] = (uint8_t)u;
}

static ft_level *level_load_blank(ft_game *game) {
  uint8_t raw[40] = {0};
  blank_put_be(raw, 40.f);
  blank_put_be(raw + 24, 0.f), blank_put_be(raw + 28, 0.f);     /* start */
  blank_put_be(raw + 32, 290.f), blank_put_be(raw + 36, -5.f);  /* finish */
  ft_level *level = level_from_bytes(raw, sizeof(raw), BR_BLANK_ID);
  if (!level) return NULL;
  snprintf(level->name, sizeof(level->name), "Blank level");
  level_visual_load(game->engine, level);
  level_opened(game, level);
  return level;
}

static ft_level *level_load_path(ft_game *game, const char *path, const char *variant) {
  (void)variant;
  if (!game || !path) return NULL;
  if (strcmp(path, BR_BLANK_ID) == 0) return level_load_blank(game);
  const ft_engine_api *api = game->engine;
  char file[1024];
  const bool ucl = strncmp(path, BR_ID_PREFIX, strlen(BR_ID_PREFIX)) == 0 &&
                   br_ucl_level_file(api, path + strlen(BR_ID_PREFIX), file, sizeof(file));
  if (ucl) {
    /* a user created level, downloaded into the cache by the UCL browser */
  } else if (strncmp(path, BR_ID_PREFIX, strlen(BR_ID_PREFIX)) == 0) {
    char rel[128];
    snprintf(rel, sizeof(rel), "tracks/%s.brtrack", path + strlen(BR_ID_PREFIX));
    api->resolve_data_path(rel, file, sizeof(file));
  } else {
    snprintf(file, sizeof(file), "%s", path);
  }
  void *data = NULL;
  size_t size = 0;
  const bool game_track = !ucl && strncmp(path, BR_ID_PREFIX, strlen(BR_ID_PREFIX)) == 0;
  if (!api->read_file(file, &data, &size) || !data) {
    if (api->log)
      api->log(FT_LOG_ERROR, "BikeRace",
               ucl          ? "Could not read the UCL: open it from the UCLs tab of the start screen to download it."
               : game_track ? "Could not read the track. Import the tracks first: drop your Bike Race APK onto the start screen."
                            : "Could not read that track file.");
    return NULL;
  }
  ft_level *level = level_from_bytes((const uint8_t *)data, size, path);
  api->free_file_data(data);
  if (!level && api->log)
    api->log(FT_LOG_ERROR, "BikeRace", "That track could not be opened: the file is broken, or the level is too big to simulate.");
  if (level) level_name_ucl(api, level);
  if (level) {
    level_visual_load(api, level);
    level_opened(game, level);
  }
  return level;
}

/* Projects store the level id followed by the raw track bytes. */
static ft_level *level_load_memory(ft_game *game, const void *data, size_t size, const char *variant) {
  (void)variant;
  const uint8_t *p = (const uint8_t *)data;
  if (!p || size < 6 || memcmp(p, "BRLV", 4) != 0) return NULL;
  const size_t id_len = (size_t)p[4] | ((size_t)p[5] << 8);
  if (6 + id_len > size || id_len >= 64) return NULL;
  char id[64];
  memcpy(id, p + 6, id_len);
  id[id_len] = '\0';
  ft_level *level = level_from_bytes(p + 6 + id_len, size - 6 - id_len, id);
  if (level && game) {
    level_name_ucl(game->engine, level); /* a UCL keeps its name in a project too */
    level_visual_load(game->engine, level);
    level_opened(game, level);
  }
  return level;
}

static size_t level_serialize(ft_game *game, const ft_level *level, void *out, size_t out_size) {
  (void)game;
  if (!level || !level->raw) return 0;
  const size_t id_len = strlen(level->id);
  const size_t needed = 6 + id_len + level->raw_size;
  if (!out) return needed;
  if (out_size < needed) return 0;
  uint8_t *p = (uint8_t *)out;
  memcpy(p, "BRLV", 4);
  p[4] = (uint8_t)(id_len & 0xff);
  p[5] = (uint8_t)(id_len >> 8);
  memcpy(p + 6, level->id, id_len);
  memcpy(p + 6 + id_len, level->raw, level->raw_size);
  return needed;
}

static void level_destroy(ft_game *game, ft_level *level) {
  if (!level) return;
  if (game && game->current_level == level) game->current_level = NULL;
  if (game && game->engine && game->engine->mesh_destroy) {
    game->engine->mesh_destroy(level->track_surface_mesh);
    game->engine->mesh_destroy(level->track_backdrop_mesh);
    game->engine->mesh_destroy(level->track_post_mesh);
    game->engine->mesh_destroy(level->track_classic_mesh);
  }
  br_track_free(&level->track);
  free(level->track_visual);
  free(level->raw);
  free(level);
}

static bool level_info(ft_game *game, const ft_level *level, ft_level_info *out) {
  (void)game;
  if (!level || !out) return false;
  out->name = level->name;
  out->width_tiles = 0;
  out->height_tiles = 0;
  out->bounds = (ft_rect){0.f, 0.f, level->view_w, level->view_h};
  out->default_spawn = to_view(level, level->track.start);
  return true;
}

/* ---- worlds ------------------------------------------------------------------ */

static void world_reset(ft_world *w, const ft_level *level) {
  memset(w, 0, sizeof(*w));
  w->level = level;
  w->finish_tick = -1;
  w->crash_tick = -1;
  br_bike_spawn(&w->bike, level ? &level->track : NULL, 0);
  /* The game's starting framing: at-rest zoom, already settled on the start. */
  w->cam_half = 1.5f;
  camera_target(w, &w->cam);
}

static ft_world *world_create(ft_game *game, const ft_world_desc *desc) {
  (void)game;
  ft_world *w = (ft_world *)malloc(sizeof(ft_world));
  if (!w) return NULL;
  world_reset(w, desc ? desc->level : NULL);
  return w;
}

static void world_destroy(ft_game *game, ft_world *world) {
  (void)game;
  free(world);
}

static void world_copy(ft_game *game, ft_world *dst, const ft_world *src) {
  (void)game;
  if (dst && src) *dst = *src;
}

static void world_step(ft_game *game, ft_world *w, const void *inputs, uint32_t player_count) {
  (void)game;
  if (!w || !w->level) return;
  br_input_record rec = {0};
  if (inputs && player_count > 0) memcpy(&rec, inputs, sizeof(rec));
  const br_input in = {rec.throttle != 0, rec.brake != 0, br_tilt_from_degrees(rec.tilt_deg), rec.ability != 0, rec.ability2 != 0};
  w->tilt_deg = rec.tilt_deg;
  w->held = (uint8_t)(in.throttle << IN_THROTTLE | in.brake << IN_BRAKE | in.ability << IN_ABILITY | in.ability2 << IN_ABILITY2);

  /* Once the bike has finished it stays where it crossed the line: the timeline goes on, the bike
   * (and the camera on it) no longer moves. */
  if (w->finish_tick < 0) {
    br_frame(&w->bike, &w->level->track, &in);
    camera_tick(w);
  }
  w->tick++;
  if (w->bike.crashed && w->crash_tick < 0) w->crash_tick = w->tick;
  if (w->bike.finished && w->finish_tick < 0) w->finish_tick = w->tick;
}

/* ---- replays (br_replay.c) ----------------------------------------------------- */

struct ft_recording {
  br_replay replay;
  char name[96];
};

static ft_recording *recording_open(ft_game *game, const void *data, size_t size, const char *name,
                                    bool (*progress)(void *user, float fraction), void *progress_user, char *error, size_t error_size) {
  (void)game;
  (void)progress;
  (void)progress_user;
  ft_recording *r = (ft_recording *)calloc(1, sizeof(*r));
  if (!r) return NULL;
  snprintf(r->name, sizeof(r->name), "%s", name ? name : "Replay");
  if (br_replay_parse(&r->replay, data, size, error, error_size)) return r;
  free(r);
  return NULL;
}

static void recording_destroy(ft_game *game, ft_recording *r) {
  (void)game;
  if (!r) return;
  br_replay_free(&r->replay);
  free(r);
}

static bool recording_info(ft_game *game, const ft_recording *r, ft_recording_info *out) {
  (void)game;
  if (!r || !out) return false;
  *out = (ft_recording_info){.struct_size = sizeof(*out),
                             .name = r->name,
                             .first_tick = 0,
                             .last_tick = r->replay.last_tick,
                             .player_count = 1,
                             .ticks_are_states = true};
  return true;
}

static bool recording_player(ft_game *game, const ft_recording *r, uint32_t index, ft_recording_player *out) {
  (void)game;
  if (!r || index != 0 || !out) return false;
  *out = (ft_recording_player){
      .struct_size = sizeof(*out), .name = r->replay.player, .first_tick = 0, .last_tick = r->replay.last_tick, .suggested = true};
  return true;
}

static bool recording_level_matches(ft_game *game, const ft_recording *r, const ft_level *level) {
  (void)game;
  return r && level && level->world == r->replay.world && level->level + 1 == r->replay.level;
}

static void recording_tick_flags(ft_game *game, const ft_recording *r, int32_t player, int32_t first_tick, uint32_t count, uint8_t *out) {
  (void)game;
  for (uint32_t i = 0; r && player == 0 && i < count; ++i) {
    const int32_t tick = first_tick + (int32_t)i;
    out[i] = tick < 0 || tick > r->replay.last_tick ? 0
                                                    : (uint8_t)(FT_RECORDING_TICK_PRESENT | (tick % 6 ? FT_RECORDING_TICK_APPROXIMATED : 0));
  }
}

/* A replay holds poses, not inputs. */
static bool recording_input(ft_game *game, const ft_recording *r, int32_t player, int32_t tick, void *out_record) {
  (void)game, (void)r, (void)player, (void)tick, (void)out_record;
  return false;
}

/* The bike as the replay has it at a tick: the rider where it was, the wheels where the bike's frame
 * puts them, as the game draws a ghost. Speeds come from the tick before. With Interpolate Replays off
 * the bike stays at each sample until the next, its speed still the one it rode at. */
static void replay_place(const ft_engine_api *api, ft_world *w, const ft_recording *r, int32_t tick) {
  br_bike start;
  br_bike_spawn(&start, NULL, w->bike.bike_index);
  br_mass *const mass = w->bike.m;
  const int32_t from = tick > 0 ? tick - 1 : 0;
  double now[3], before[3];
  br_replay_pose(&r->replay, tick, now);
  br_replay_pose(&r->replay, from, before);
  const bool hold = api && api->interpolate_replays && !api->interpolate_replays();
  double held[3], held_before[3];
  br_replay_sample(&r->replay, tick, held);
  br_replay_sample(&r->replay, from, held_before);
  for (int i = 0; i < BR_MASS_COUNT; ++i) {
    const double x = start.m[i].pos.x - start.m[BR_RIDER].pos.x, y = start.m[i].pos.y - start.m[BR_RIDER].pos.y;
    const double px = now[0] + cos(now[2]) * x - sin(now[2]) * y, py = now[1] + sin(now[2]) * x + cos(now[2]) * y;
    const double qx = before[0] + cos(before[2]) * x - sin(before[2]) * y, qy = before[1] + sin(before[2]) * x + cos(before[2]) * y;
    mass[i].pos = (br_vec){(float)px, (float)py};
    mass[i].vel = (br_vec){(float)((px - qx) * BR_TICKS_PER_SECOND), (float)((py - qy) * BR_TICKS_PER_SECOND)};
    double along = (px - qx) * cos(now[2]) + (py - qy) * sin(now[2]);
    if (hold) {
      const double hx = held[0] + cos(held[2]) * x - sin(held[2]) * y, hy = held[1] + sin(held[2]) * x + cos(held[2]) * y;
      const double bx = held_before[0] + cos(held_before[2]) * x - sin(held_before[2]) * y;
      const double by = held_before[1] + sin(held_before[2]) * x + cos(held_before[2]) * y;
      mass[i].pos = (br_vec){(float)hx, (float)hy};
      along = (hx - bx) * cos(held[2]) + (hy - by) * sin(held[2]);
    }
    if (i == BR_RIDER) continue;
    /* the wheels roll the way they go */
    mass[i].angle = (float)remainder(mass[i].angle - along / 0.1 * 57.29577951308232, 360.0);
    mass[i].spin = 0.f;
  }
}

static void world_step_playback(ft_game *game, ft_world *w, const void *inputs, const ft_player_playback *playback, uint32_t player_count) {
  const ft_recording *r = playback && player_count > 0 ? playback[0].recording : NULL;
  if (!r || !w || !w->level) {
    world_step(game, w, inputs, player_count);
    return;
  }
  w->tilt_deg = 0.f;
  w->held = 0;
  w->tick++;
  replay_place(game->engine, w, r, playback[0].tick);
  camera_tick(w);
  if (playback[0].tick >= r->replay.last_tick && w->finish_tick < 0) {
    w->bike.finished = true;
    w->finish_tick = w->tick;
  }
}

static void world_place_playback(ft_game *game, ft_world *w, const ft_player_playback *playback, uint32_t player_count) {
  (void)game;
  if (!w || !w->level || !playback || player_count == 0 || !playback[0].recording) return;
  replay_place(game->engine, w, playback[0].recording, playback[0].tick);
  camera_target(w, &w->cam);
}

static void recording_request(ft_game *game) {
  (void)game;
  br_replay_open();
}

static int32_t world_tick(ft_game *game, const ft_world *w) {
  (void)game;
  return w ? w->tick : 0;
}

static int32_t world_player_count(ft_game *game, const ft_world *w) {
  (void)game;
  (void)w;
  return 1;
}

static bool world_player_view(ft_game *game, const ft_world *w, int32_t player, ft_player_view *out) {
  (void)game;
  if (!w || player != 0 || !out) return false;
  const br_mass *rider = &w->bike.m[w->bike.rider];
  out->position = to_view(w->level, rider->pos);
  out->velocity = vel_to_view(rider->vel);
  out->aim = (ft_vec2){0.f, 0.f};
  out->flags = 0;
  if (!w->bike.crashed) out->flags |= FT_PLAYER_ALIVE;
  if (w->bike.finished) out->flags |= FT_PLAYER_FINISHED;
  if (w->bike.crashed) out->flags |= FT_PLAYER_DISABLED;
  out->run_start_tick = 0;
  return true;
}

static size_t world_serialize(ft_game *game, const ft_world *w, void *out, size_t out_size) {
  (void)game;
  if (!w) return 0;
  if (!out) return sizeof(ft_world);
  if (out_size < sizeof(ft_world)) return 0;
  memcpy(out, w, sizeof(ft_world));
  return sizeof(ft_world);
}

/* A world saved before the bike had its last fields (the hanging-fix timer, then the offline bikes' state):
 * the same bytes, with the bike ending at `bike_end`. */
static size_t world_size_with_bike_end(size_t bike_end) {
  const size_t tail = offsetof(ft_world, cam_half) + sizeof(float) - offsetof(ft_world, finish_tick);
  const size_t used = offsetof(ft_world, bike) + bike_end + tail;
  const size_t align = _Alignof(ft_world);
  return (used + align - 1) / align * align;
}

static bool world_deserialize(ft_game *game, ft_world *w, const void *data, size_t size) {
  (void)game;
  if (!w || !data) return false;
  const ft_level *level = w->level; /* the level belongs to this session */
  const size_t bike_ends[3] = {offsetof(br_bike, monster_ride), offsetof(br_bike, hang_time), offsetof(br_bike, plane_trail)};
  if (size >= sizeof(ft_world)) {
    memcpy(w, data, sizeof(ft_world));
  } else {
    int legacy = -1;
    for (int k = 0; k < 2 && legacy < 0; ++k)
      if (size == world_size_with_bike_end(bike_ends[k])) legacy = k;
    if (legacy < 0) return false;
    /* the bike's missing fields start at zero, as a fresh bike's */
    const uint8_t *src = (const uint8_t *)data;
    const size_t head = offsetof(ft_world, bike) + bike_ends[legacy];
    const size_t room = sizeof(ft_world) - offsetof(ft_world, finish_tick);
    memset(w, 0, sizeof(*w));
    memcpy(w, src, head);
    memcpy((uint8_t *)w + offsetof(ft_world, finish_tick), src + head, size - head > room ? room : size - head);
  }
  w->level = level;
  return true;
}

/* ---- input accessors --------------------------------------------------------- */

static void input_default(ft_game *game, void *record) {
  (void)game;
  memset(record, 0, sizeof(br_input_record));
}

static int64_t input_get(ft_game *game, const void *record, uint32_t field) {
  (void)game;
  const br_input_record *in = (const br_input_record *)record;
  switch (field) {
  case IN_THROTTLE: return in->throttle != 0;
  case IN_BRAKE: return in->brake != 0;
  case IN_TILT: return (int64_t)lroundf(in->tilt_deg);
  case IN_ABILITY: return in->ability != 0;
  case IN_ABILITY2: return in->ability2 != 0;
  default: return 0;
  }
}

static void input_set(ft_game *game, void *record, uint32_t field, int64_t value) {
  (void)game;
  br_input_record *in = (br_input_record *)record;
  switch (field) {
  case IN_THROTTLE: in->throttle = value ? 1 : 0; break;
  case IN_BRAKE: in->brake = value ? 1 : 0; break;
  case IN_TILT: in->tilt_deg = (float)(value > 30 ? 30 : value < -30 ? -30 : value); break; /* as input_set_float */
  case IN_ABILITY: in->ability = (uint8_t)(value & 1); break; /* the toggle key adds 1: 1 + 1 = 2 is off */
  case IN_ABILITY2: in->ability2 = (uint8_t)(value & 1); break;
  default: break;
  }
}

static float input_get_float(ft_game *game, const void *record, uint32_t field) {
  const br_input_record *in = (const br_input_record *)record;
  return field == IN_TILT ? in->tilt_deg : (float)input_get(game, record, field);
}

static void input_set_float(ft_game *game, void *record, uint32_t field, float value) {
  br_input_record *in = (br_input_record *)record;
  if (field != IN_TILT) {
    input_set(game, record, field, value != 0.f);
    return;
  }
  /* +-30 is where the game's tilt saturates, so nudging past it would only add dead travel */
  if (value > 30.f) value = 30.f;
  if (value < -30.f) value = -30.f;
  /* the smallest tilt change is 0.001 degrees (rounded as the editor rounds mouse tilt) */
  in->tilt_deg = (float)(round((double)value * 1000.0) / 1000.0);
}

static ft_vec2 input_get_vec2(ft_game *game, const void *record, uint32_t field) {
  (void)game;
  (void)record;
  (void)field;
  return (ft_vec2){0.f, 0.f};
}

static void input_set_vec2(ft_game *game, void *record, uint32_t field, ft_vec2 value) {
  (void)game;
  (void)record;
  (void)field;
  (void)value;
}

static void input_describe(ft_game *game, const void *record, char *out, size_t out_size) {
  (void)game;
  const br_input_record *in = (const br_input_record *)record;
  char tilt[24] = "";
  if (in->tilt_deg != 0.f) snprintf(tilt, sizeof(tilt), " %+.1f deg", in->tilt_deg);
  snprintf(out, out_size, "%s%s%s%s%s", in->throttle ? "T" : "", in->brake ? "B" : "", in->ability ? "A" : "", in->ability2 ? "J" : "", tilt);
}

/* ---- entity properties ------------------------------------------------------- */

static int32_t entity_count(ft_game *game, const ft_world *w, uint32_t entity_class) {
  (void)game;
  if (entity_class == CLASS_PLAYER) return 1;
  if (entity_class == CLASS_WHEEL) return w && w->level ? WHEEL_COUNT : 0;
  return 0;
}

static bool wheel_prop_get(const ft_world *w, int32_t wheel, uint32_t prop, ft_value *out) {
  if (wheel < 0 || wheel >= WHEEL_COUNT) return false;
  const br_mass *m = &w->bike.m[wheel == WHEEL_FRONT ? w->bike.front : w->bike.rear];
  switch (prop) {
  case WPROP_POSITION:
    out->kind = FT_VALUE_VEC2;
    out->as.v = to_view(w->level, m->pos);
    return true;
  case WPROP_WHEEL:
    out->kind = FT_VALUE_INT;
    out->as.i = wheel;
    return true;
  case WPROP_ON_GROUND:
    out->kind = FT_VALUE_BOOL;
    out->as.b = wheel == WHEEL_FRONT ? w->bike.front_touch : w->bike.rear_touch;
    return true;
  default:
    return false;
  }
}

/* Prediction look of the wheel paths: the hitbox colours (white in the air, darkened white touching),
 * a little thinner than the rider's line. */
static bool entity_trail(ft_game *game, const ft_world *w, uint32_t entity_class, int32_t entity, ft_entity_trail *out) {
  (void)game;
  if (!w || !out) return false;
  const uint32_t size = out->struct_size ? out->struct_size : (uint32_t)sizeof(*out);
  if (entity_class != CLASS_WHEEL || entity < 0 || entity >= WHEEL_COUNT) return false;
  memset(out, 0, sizeof(*out));
  out->struct_size = size;
  const bool touching = entity == WHEEL_FRONT ? w->bike.front_touch : w->bike.rear_touch;
  out->color = touching ? kWheelGround : kWheelAir;
  out->width = 0.7f;
  return true;
}

static bool entity_prop_get(ft_game *game, const ft_world *w, uint32_t entity_class, int32_t entity, uint32_t prop, ft_value *out) {
  (void)game;
  if (!w || !out) return false;
  if (entity_class == CLASS_WHEEL) return wheel_prop_get(w, entity, prop, out);
  if (entity_class != CLASS_PLAYER || entity != 0) return false;
  const br_mass *rider = &w->bike.m[w->bike.rider];
  switch (prop) {
  case PROP_BIKE:
    out->kind = FT_VALUE_INT;
    out->as.i = (int64_t)bike_code(w->bike.bike_index);
    return true;
  case PROP_BIKE_NAME:
    out->kind = FT_VALUE_STRING;
    out->as.s = br_bike_get(w->bike.bike_index)->name;
    return true;
  case PROP_POSITION:
    out->kind = FT_VALUE_VEC2;
    out->as.v = to_view(w->level, rider->pos);
    return true;
  case PROP_VELOCITY:
    out->kind = FT_VALUE_VEC2;
    out->as.v = vel_to_view(rider->vel);
    return true;
  case PROP_STATE:
    out->kind = FT_VALUE_INT;
    out->as.i = (int64_t)w->bike.state;
    return true;
  case PROP_REAR_TOUCH:
    out->kind = FT_VALUE_BOOL;
    out->as.b = w->bike.rear_touch;
    return true;
  case PROP_FRONT_TOUCH:
    out->kind = FT_VALUE_BOOL;
    out->as.b = w->bike.front_touch;
    return true;
  case PROP_BIKE_STYLE:
    out->kind = FT_VALUE_INT;
    out->as.i = w->style > 0 && w->style <= BR_STYLE_COUNT ? kBikeStyles[w->style - 1].type * 10 + kBikeStyles[w->style - 1].style : 0;
    return true;
  default:
    return false;
  }
}

/* Only the bike and its look can be set, and only on a world that has not started: the bike is placed at the
 * level's start exactly as the game places it, so a run stays identical to the game's. Physics
 * state is read-only, since editing it mid-run could not be reproduced in the game. */
static bool entity_prop_set(ft_game *game, ft_world *w, uint32_t entity_class, int32_t entity, uint32_t prop, const ft_value *value) {
  (void)game;
  if (!w || !value || entity_class != 0 || entity != 0 || value->kind != FT_VALUE_INT) return false;
  if (w->tick != 0) return false;
  if (prop == PROP_BIKE_STYLE) {
    w->style = value->as.i > 0 ? (uint8_t)(1 + bike_style_find((int32_t)(value->as.i / 10), value->as.i % 10)) : 0;
    return true;
  }
  if (prop != PROP_BIKE) return false;
  br_bike_spawn(&w->bike, w->level ? &w->level->track : NULL, bike_from_code(value->as.i));
  return true;
}

/* ---- rendering: hitbox view -------------------------------------------------- */

/* Line widths in world units; the default framing shows ~3 units of height. */
#define W_THIN 0.006f
#define W_MED 0.012f

/* The stroke lies inside `radius`, so the ring's outer edge is exactly the collision circle. */
static void draw_ring(const ft_engine_api *api, const ft_level *L, float z, br_vec centre, float radius, ft_color color) {
  radius -= W_MED * 0.5f;
  ft_vec2 pts[32];
  for (int i = 0; i < 32; ++i) {
    const float a = (float)i * (6.2831853f / 32.f);
    pts[i] = to_view(L, (br_vec){centre.x + cosf(a) * radius, centre.y + sinf(a) * radius});
  }
  api->draw_polyline_smooth(z, pts, 32, color, W_MED, true);
}

static void draw_cross(const ft_engine_api *api, const ft_level *L, float z, br_vec p, float size, ft_color color) {
  api->draw_line(z, to_view(L, (br_vec){p.x - size, p.y}), to_view(L, (br_vec){p.x + size, p.y}), color, W_THIN);
  api->draw_line(z, to_view(L, (br_vec){p.x, p.y - size}), to_view(L, (br_vec){p.x, p.y + size}), color, W_THIN);
}

/* ---- the plane's wake (MaxPlaneTrail) ---------------------------------------------------------------
 * A soft, fading ribbon of air behind the plane while its wings bite. Like the mod, it remembers where the
 * plane has been while the run plays forward, and starts over when the time jumps (scrubbing back or
 * skipping ahead); one path per world, and another for that world drawn faded. */
#define WAKE_HISTORY 16
#define WAKE_RAILS 8
static const float kWakeRail[WAKE_RAILS] = {-1.f, -.62f, -.38f, -.12f, .22f, .47f, .72f, 1.f};
static const float kWakeCoverage[WAKE_RAILS] = {0.f, .13f, .58f, .2f, .76f, .39f, .11f, 0.f};

typedef struct wake_path {
  bool used;
  int key;
  float x[WAKE_HISTORY], y[WAKE_HISTORY], power[WAKE_HISTORY], at[WAKE_HISTORY], along[WAKE_HISTORY];
  int count, next;
  float distance, last_emission, last_emission_distance, last_time, last_x, last_y;
} wake_path;
static wake_path g_wakes[8];

static float wake_smooth(float t) {
  const float v = fmaxf(0.f, fminf(1.f, t));
  return v * v * (3.f - (v * 2.f));
}

static float wake_fade(float distance, float age) {
  return (1.f - wake_smooth(distance / 1.25f)) * (1.f - wake_smooth((age - .09f) / .42999998f));
}

static void wake_restart(wake_path *p) {
  p->count = 0;
  p->distance = 0.f;
  p->last_emission = -INFINITY;
}

/* MaxPlaneTrail.Path.update */
static void wake_update(wake_path *p, float x, float y, float power, float time) {
  const float dx = x - p->last_x, dy = y - p->last_y, d2 = dx * dx + dy * dy;
  if (isfinite(p->last_time) && !(time < p->last_time || time - p->last_time > .24f || d2 > .64f))
    p->distance += sqrtf(d2);
  else
    wake_restart(p);
  p->last_x = x;
  p->last_y = y;
  p->last_time = time;
  if (power > .025f) {
    p->last_emission = time;
    p->last_emission_distance = p->distance;
  }
  const int prev = (p->next + WAKE_HISTORY - 1) % WAKE_HISTORY;
  if (p->count > 0) {
    const float moved = p->distance - p->along[prev];
    if (moved < .082f && (moved < .021f || time - p->at[prev] < .033f)) return;
  }
  p->x[p->next] = x;
  p->y[p->next] = y;
  p->power[p->next] = power;
  p->at[p->next] = time;
  p->along[p->next] = p->distance;
  p->next = (p->next + 1) % WAKE_HISTORY;
  p->count = p->count + 1 < WAKE_HISTORY ? p->count + 1 : WAKE_HISTORY;
}

static void draw_wake_triangle(const ft_engine_api *api, const ft_level *L, const br_vec v[3], const float a[3], const ft_color tint) {
  const float alpha = (a[0] + a[1] + a[2]) * (1.f / 3.f);
  if (alpha <= .002f) return;
  api->draw_triangle(4.8f, to_view(L, v[0]), to_view(L, v[1]), to_view(L, v[2]), (ft_color){tint.r, tint.g, tint.b, alpha});
}

/* MaxPlaneTrail.draw: `at` is where the air leaves the plane, `power` the wake's strength, `time` the
 * plane's flying clock. */
static void draw_plane_wake(const ft_engine_api *api, const ft_level *L, int key, br_vec at, float power, float time, float opacity) {
  if (!api->draw_triangle || !isfinite(at.x) || !isfinite(at.y) || !isfinite(time)) return;
  wake_path *p = NULL;
  for (size_t i = 0; i < sizeof(g_wakes) / sizeof(g_wakes[0]) && !p; ++i)
    if (g_wakes[i].used && g_wakes[i].key == key) p = &g_wakes[i];
  if (!p) {
    if (power <= .025f) return;
    for (size_t i = 0; i < sizeof(g_wakes) / sizeof(g_wakes[0]) && !p; ++i)
      if (!g_wakes[i].used) p = &g_wakes[i];
    if (!p) p = &g_wakes[0];
    memset(p, 0, sizeof(*p));
    p->used = true;
    p->key = key;
    p->last_time = NAN;
    p->last_emission = -INFINITY;
  }
  wake_update(p, at.x, at.y, power, time);
  if (time - p->last_emission >= .52f || p->distance - p->last_emission_distance >= 1.25f) {
    p->used = false;
    return;
  }
  /* collect: the newest point first, then the history back to 1.25 long or 0.52 seconds old */
  float x[WAKE_HISTORY + 1], y[WAKE_HISTORY + 1], dist[WAKE_HISTORY + 1], age[WAKE_HISTORY + 1], pw[WAKE_HISTORY + 1];
  x[0] = at.x, y[0] = at.y, dist[0] = 0.f, age[0] = 0.f, pw[0] = power;
  int n = 1;
  for (int i = 1; i <= p->count; ++i) {
    const int k = (p->next + WAKE_HISTORY - i) % WAKE_HISTORY;
    const float d = p->distance - p->along[k];
    if (d - dist[n - 1] < .006f) continue;
    x[n] = p->x[k], y[n] = p->y[k], dist[n] = d, age[n] = time - p->at[k], pw[n] = p->power[k];
    ++n;
    if (d >= 1.25f || time - p->at[k] >= .52f) break;
  }
  if (n < 2 || opacity <= 0.f) return;
  /* the ribbon: eight rails across each point, a little wider and greyer toward the tail */
  br_vec v[WAKE_HISTORY + 1][WAKE_RAILS];
  float a[WAKE_HISTORY + 1][WAKE_RAILS], shade[WAKE_HISTORY + 1];
  const int last = n - 1;
  const float length = dist[last], tail = fminf(.18f, .65f * length);
  float nx = 0.f, ny = 1.f;
  for (int i = 0; i < n; ++i) {
    const int i0 = i > 0 ? i - 1 : 0, i1 = i + 1 < last ? i + 1 : last;
    const float dx = x[i0] - x[i1], dy = y[i0] - y[i1], len = hypotf(dx, dy);
    if (len > .005f) nx = -dy / len, ny = dx / len;
    const float along = wake_smooth(dist[i] / 1.25f);
    const float width = .06f * along + .042f;
    const float fade = .94f * opacity * pw[i] * wake_fade(dist[i], age[i]) * wake_smooth((length - dist[i]) / tail);
    shade[i] = .85f - .15f * along;
    for (int r = 0; r < WAKE_RAILS; ++r) {
      const float off = kWakeRail[r] * width;
      v[i][r] = (br_vec){x[i] + nx * off, y[i] + ny * off};
      a[i][r] = kWakeCoverage[r] * fade;
    }
  }
  /* the mod's colours blend smoothly from rail to rail; flat triangles do it in a few steps across each */
  enum { STEPS = 3 };
  for (int i = 0; i < last; ++i) {
    const ft_color tint = {(shade[i] + shade[i + 1]) * .5f, .95f - .025f * (wake_smooth(dist[i] / 1.25f) + wake_smooth(dist[i + 1] / 1.25f)), 1.f, 1.f};
    for (int r = 0; r + 1 < WAKE_RAILS; ++r)
      for (int s = 0; s < STEPS; ++s) {
        const float t0 = (float)s / STEPS, t1 = (float)(s + 1) / STEPS;
        br_vec q[4];
        float qa[4];
        for (int c = 0; c < 4; ++c) {
          const int row = i + (c & 1);
          const float t = c < 2 ? t0 : t1;
          q[c] = (br_vec){v[row][r].x + (v[row][r + 1].x - v[row][r].x) * t, v[row][r].y + (v[row][r + 1].y - v[row][r].y) * t};
          qa[c] = a[row][r] + (a[row][r + 1] - a[row][r]) * t;
        }
        const br_vec t_a[3] = {q[0], q[1], q[2]}, t_b[3] = {q[2], q[1], q[3]};
        const float a_a[3] = {qa[0], qa[1], qa[2]}, a_b[3] = {qa[2], qa[1], qa[3]};
        draw_wake_triangle(api, L, t_a, a_a, tint);
        draw_wake_triangle(api, L, t_b, a_b, tint);
      }
  }
}

/* One offline-art sprite, centred at `centre` (game units), `w` by `h`, turned by `rotation` (radians). */
static void draw_offline_art(const ft_engine_api *api, const ft_level *L, int art, br_vec centre, float w, float h, float rotation,
                             float opacity, float z) {
  const br_bike_sprite *sprite = &g_offline_art[art];
  if (!sprite->atlas) return;
  const ft_sprite_draw draw = {to_view(L, centre), {w, h}, rotation, 0, {1.f, 1.f, 1.f, opacity}, {1.f, 1.f}};
  api->draw_sprites(sprite->atlas, z, &draw, 1);
}

/* A point `along` the angle and `up` across it from `p` (the game's rotated offsets). */
static br_vec offset_turned(br_vec p, float c, float s, float along, float up) {
  return (br_vec){(p.x + (c * along)) - (s * up), p.y + (s * along) + (c * up)};
}

/* MaxMonsterArt's shock: a piston from the chassis point `from` to the wheel's axle, with its coil housing
 * on the chassis end (at most 0.19 long). */
static void draw_monster_shock(const ft_engine_api *api, const ft_level *L, br_vec from, br_vec axle, float opacity) {
  const float dx = axle.x - from.x, dy = axle.y - from.y;
  const float len = (float)hypot((double)dx, (double)dy);
  if (!isfinite(len) || len < .004f) return;
  const float angle = (float)atan2((double)dy, (double)dx);
  draw_offline_art(api, L, OFF_MONSTER_PISTON, (br_vec){from.x + dx * .5423729f, from.y + .5423729f * dy}, (128.f * len) / 118.f, .102f,
                   angle, opacity, 4.95f);
  const float coil = fminf(.19f, len * .58f), at = coil / (len * 2.f);
  draw_offline_art(api, L, OFF_MONSTER_HOUSING, (br_vec){from.x + dx * at, from.y + dy * at}, coil, .066f, angle, opacity, 4.96f);
}

/* ---- the Phase Bike's body, as Bike Race Deluxe draws it (MaxPhaseArt): a grid over the picture whose
 * fork follows the front wheel and whose swingarm follows the rear one. */

/* The grid's lines, in the picture's pixels; the last ones are the crop's (the Ghost bike's e0.J on 512). */
static const float kPhaseColumns[] = {0.f, 42.f, 60.41f, 80.f, 106.f, 146.f, 241.f, 263.f, 282.f, 302.f, 320.52f, 342.f, 369.f, 400.f};
static const float kPhaseRows[] = {0.f, 222.f, 243.f, 261.f, 277.f, 288.f, 303.f, 315.41f, 320.2f, 337.f, 340.f};
enum { PHASE_COLUMNS = sizeof(kPhaseColumns) / sizeof(kPhaseColumns[0]), PHASE_ROWS = sizeof(kPhaseRows) / sizeof(kPhaseRows[0]) };
static ft_mesh *g_phase_mesh;
static ft_pipeline *g_phase_pipeline;
static bool g_phase_failed; /* the shaders or the mesh would not load: not retried every frame */

static float phase_ease(float t) {
  t = fmaxf(0.f, fminf(1.f, t));
  return t * t * (3.f - t * 2.f);
}

static bool phase_body_ready(const ft_engine_api *api) {
  if (g_phase_mesh && g_phase_pipeline) return true;
  if (g_phase_failed || !api->mesh_create || !api->draw_mesh || !api->camera_get) return false;
  g_phase_failed = true; /* until both are made below */
  ft_vertex vertices[PHASE_ROWS * PHASE_COLUMNS];
  uint32_t indices[(PHASE_ROWS - 1) * (PHASE_COLUMNS - 1) * 6], n = 0;
  memset(vertices, 0, sizeof(vertices));
  /* the axles in the picture are (60.41, 315.41) and (320.52, 320.2): turned and sized onto the wheels' places */
  const float span = hypotf(260.11f, 4.79f), unit = .37f / span, c = 260.11f / span, s = 4.79f / span;
  for (int r = 0; r < PHASE_ROWS; ++r)
    for (int k = 0; k < PHASE_COLUMNS; ++k) {
      ft_vertex *v = &vertices[r * PHASE_COLUMNS + k];
      const float px = kPhaseColumns[k], py = kPhaseRows[r], x = px - 190.465f, y = 317.805f - py;
      v->pos = (ft_vec2){unit * (c * x - s * y) - .015f, unit * (s * x + c * y) - .2f};
      v->color[0] = phase_ease((py - 222.f) / 78.f) * (1.f - phase_ease((fabsf(px - ((py - 320.2f) * .35f + 320.52f)) - 20.f) / 19.f));
      v->color[1] = phase_ease((py - 277.f) / 26.f) * (1.f - phase_ease((px - 99.f) / 47.f));
      v->uv = (ft_vec2){px / 512.f, py / 512.f};
      if (r + 1 < PHASE_ROWS && k + 1 < PHASE_COLUMNS) {
        const uint32_t at = (uint32_t)(r * PHASE_COLUMNS + k), below = at + PHASE_COLUMNS;
        const uint32_t quad[6] = {below, below + 1, at, below + 1, at + 1, at};
        memcpy(&indices[n], quad, sizeof(quad));
        n += 6;
      }
    }
  if (!g_phase_pipeline) g_phase_pipeline = mesh_pipeline_load(api, "phase");
  if (g_phase_pipeline && !g_phase_mesh)
    g_phase_mesh = api->mesh_create(vertices, PHASE_ROWS * PHASE_COLUMNS, sizeof(ft_vertex), indices, n);
  g_phase_failed = !g_phase_mesh || !g_phase_pipeline;
  return !g_phase_failed;
}

/* `centre` is where the body's own frame has its origin, and `angle` its turn. */
static void draw_phase_body(const ft_engine_api *api, const ft_level *L, br_vec centre, float angle, const br_vec pos[BR_MASS_COUNT],
                            float opacity) {
  const float c = cosf(angle), s = sinf(angle);
  if (!phase_body_ready(api)) { /* the picture as it is, without the suspension */
    const float unit = .37f / hypotf(260.11f, 4.79f), x = 256.f - 190.465f, y = 317.805f - 256.f, tilt = atan2f(4.79f, 260.11f);
    draw_offline_art(api, L, OFF_PHASE_BODY,
                     offset_turned(centre, c, s, unit * (cosf(tilt) * x - sinf(tilt) * y) - .015f, unit * (sinf(tilt) * x + cosf(tilt) * y) - .2f),
                     unit * 512.f, unit * 512.f, angle + tilt, opacity, 5.f);
    return;
  }
  ft_camera camera = {0};
  camera.struct_size = sizeof(camera);
  api->camera_get(&camera);
  const float fx = pos[BR_FRONT].x - centre.x, fy = pos[BR_FRONT].y - centre.y;
  const float rx = pos[BR_REAR].x - centre.x, ry = pos[BR_REAR].y - centre.y;
  const ft_vec2 at = to_view(L, centre);
  const float uniforms[16] = {camera.visible.x, camera.visible.y, camera.visible.w, camera.visible.h,
                              at.x, at.y, c, s,
                              fx * c + fy * s - .17f, fy * c - fx * s + .2f, rx * c + ry * s + .2f, ry * c - rx * s + .2f,
                              1.f, 1.f, 1.f, opacity};
  ft_texture *textures[] = {g_offline_art[OFF_PHASE_BODY].texture};
  api->draw_mesh(g_phase_pipeline, 5.f, g_phase_mesh, textures, 1, uniforms, sizeof(uniforms));
}

static void phase_body_destroy(const ft_engine_api *engine) {
  if (!engine) return;
  if (g_phase_mesh && engine->mesh_destroy) engine->mesh_destroy(g_phase_mesh);
  if (g_phase_pipeline && engine->pipeline_destroy) engine->pipeline_destroy(g_phase_pipeline);
  g_phase_mesh = NULL;
  g_phase_pipeline = NULL;
  g_phase_failed = false;
}

/* The offline mod's bikes as it draws them (MaxBikeArt/MaxWheels for the magnet, MaxMonsterArt.drawBike,
 * MaxPlaneArt.NativeBody.draw); the body layout for all three is the Regular bike's (the mod's visualMap).
 * False when the art is missing, so the Regular bike is drawn instead. */
static bool draw_offline_bike(const ft_engine_api *api, const ft_level *L, const br_bike *b, const br_vec pos[BR_MASS_COUNT], float opacity,
                              uint8_t ability, int wake_key) {
  static const int magnet[] = {OFF_MAGNET_BODY, OFF_MAGNET_WHEEL};
  static const int monster[] = {OFF_MONSTER_BODY, OFF_MONSTER_TIRE, OFF_MONSTER_PISTON, OFF_MONSTER_HOUSING};
  static const int plane[] = {OFF_PLANE_BODY, OFF_PLANE_TIRE};
  const float wheelbase = atan2f(pos[BR_FRONT].y - pos[BR_REAR].y, pos[BR_FRONT].x - pos[BR_REAR].x);
  const float front_turn = b->m[BR_FRONT].angle * .01745329252f, rear_turn = b->m[BR_REAR].angle * .01745329252f;
  if (ability == BR_ABILITY_PHASE) {
    static const int phase[] = {OFF_PHASE_BODY, OFF_PHASE_WHEEL};
    if (!offline_art_ready(api, phase, 2)) return false;
    draw_offline_art(api, L, OFF_PHASE_WHEEL, pos[BR_FRONT], .2f, .2f, front_turn, opacity, 4.9f);
    draw_offline_art(api, L, OFF_PHASE_WHEEL, pos[BR_REAR], .2f, .2f, rear_turn, opacity, 4.9f);
    /* on the Ghost bike's layout (K.Q (0, -0.01)), which Deluxe gives it */
    if (!b->crashed) draw_phase_body(api, L, offset_turned(pos[BR_RIDER], cosf(wheelbase), sinf(wheelbase), 0.f, -.12f), wheelbase, pos, opacity);
    return true;
  }
  if (ability == BR_ABILITY_PHASE_MONSTER_PLANE) {
    /* The three in one: the Monster's tires and shocks, the Plane's body in Phase's colours where the Monster's
     * chassis goes (a little bigger, to sit on the big tires), and the Plane's wake from its tail fin. */
    static const int pmp[] = {OFF_PMP_BODY, OFF_MONSTER_TIRE, OFF_MONSTER_PISTON, OFF_MONSTER_HOUSING};
    if (!offline_art_ready(api, pmp, 4)) return false;
    draw_offline_art(api, L, OFF_MONSTER_TIRE, pos[BR_FRONT], .3f, .3f, front_turn, opacity, 4.9f);
    draw_offline_art(api, L, OFF_MONSTER_TIRE, pos[BR_REAR], .3f, .3f, rear_turn, opacity, 4.9f);
    const float c = cosf(wheelbase), s = sinf(wheelbase);
    const br_vec body = {pos[BR_RIDER].x + .12f * s, pos[BR_RIDER].y - .12f * c};
    const br_vec chassis = {body.x + c * .09685547f, body.y + .09685547f * s};
    const float width = .64f, scale = width / .58666664f;
    if (wake_key >= 0)
      draw_plane_wake(api, L, wake_key, offset_turned(chassis, c, s, -.235f * scale, -.0895f * scale), b->plane_trail, b->plane_trail_time,
                      opacity);
    if (b->crashed) return true;
    draw_monster_shock(api, L, offset_turned(chassis, c, s, -.16884764f, -.10501953f), pos[BR_REAR], opacity);
    draw_monster_shock(api, L, offset_turned(chassis, c, s, .16476563f, -.10353515f), pos[BR_FRONT], opacity);
    draw_offline_art(api, L, OFF_PMP_BODY, chassis, width, .38666666f * scale, wheelbase, opacity, 5.f);
    return true;
  }
  if (ability == BR_ABILITY_PLANE || ability == BR_ABILITY_PHASE_MAGNET_PLANE) {
    /* the Phase Magnet Plane bike: the Plane's body in the Magnet's navy and cyan with Phase's skull, on the
     * Magnet's wheels at the Plane's tire sizes */
    static const int pmgp[] = {OFF_PMGP_BODY, OFF_MAGNET_WHEEL};
    const bool mixed = ability == BR_ABILITY_PHASE_MAGNET_PLANE;
    if (!(mixed ? offline_art_ready(api, pmgp, 2) : offline_art_ready(api, plane, 2))) return false;
    const int tire = mixed ? OFF_MAGNET_WHEEL : OFF_PLANE_TIRE;
    /* tires the size of the physics' wheels: 0.156 rear, 0.104 front */
    draw_offline_art(api, L, tire, pos[BR_FRONT], .104f, .104f, front_turn, opacity, 4.9f);
    draw_offline_art(api, L, tire, pos[BR_REAR], .156f, .156f, rear_turn, opacity, 4.9f);
    const float dx = pos[BR_FRONT].x - pos[BR_REAR].x, dy = pos[BR_FRONT].y - pos[BR_REAR].y;
    const float len = (float)hypot((double)dx, (double)dy);
    if (len <= .05f || !isfinite(len)) return true;
    const br_vec mid = {pos[BR_REAR].x + dx * .5f, pos[BR_REAR].y + dy * .5f};
    if (wake_key >= 0)
      draw_plane_wake(api, L, wake_key, offset_turned(mid, dx / len, dy / len, -.24659999f, .07053334f), b->plane_trail, b->plane_trail_time,
                      opacity);
    if (b->crashed) return true;
    draw_offline_art(api, L, mixed ? OFF_PMGP_BODY : OFF_PLANE_BODY, offset_turned(mid, dx / len, dy / len, -.011666667f, .16f), .58666664f, .38666666f, wheelbase,
                     opacity, 5.f);
    return true;
  }
  if (ability != BR_ABILITY_MAGNET && ability != BR_ABILITY_MONSTER) return false;
  const bool is_monster = ability == BR_ABILITY_MONSTER;
  if (is_monster ? !offline_art_ready(api, monster, 4) : !offline_art_ready(api, magnet, 2)) return false;
  const int wheel = is_monster ? OFF_MONSTER_TIRE : OFF_MAGNET_WHEEL;
  const float wheel_size = is_monster ? .3f : .2f;
  draw_offline_art(api, L, wheel, pos[BR_FRONT], wheel_size, wheel_size, front_turn, opacity, 4.9f);
  draw_offline_art(api, L, wheel, pos[BR_REAR], wheel_size, wheel_size, rear_turn, opacity, 4.9f);
  if (b->crashed) return true;
  /* the body where the game puts the Regular bike's (K.a with K.P 0.53866667, K.Q (0, -0.01)) */
  const float c = cosf(wheelbase), s = sinf(wheelbase);
  const float ox = 0.f, oy = -.11f - .01f;
  const br_vec body = {pos[BR_RIDER].x + ox * c - oy * s, pos[BR_RIDER].y + ox * s + oy * c};
  if (!is_monster) {
    const float width = .53866667f;
    draw_offline_art(api, L, OFF_MAGNET_BODY, body, width, width * .6640625f / .7890625f, wheelbase, opacity, 5.f);
    return true;
  }
  const br_vec chassis = {body.x + c * .09685547f, body.y + .09685547f * s};
  draw_monster_shock(api, L, offset_turned(chassis, c, s, -.16884764f, -.10501953f), pos[BR_REAR], opacity);
  draw_monster_shock(api, L, offset_turned(chassis, c, s, .16476563f, -.10353515f), pos[BR_FRONT], opacity);
  draw_offline_art(api, L, OFF_MONSTER_BODY, chassis, .57f, .38f, wheelbase, opacity, 5.f);
  return true;
}

static void draw_bike_sprite(const ft_engine_api *api, const ft_level *L, const br_bike *b, const br_vec pos[BR_MASS_COUNT], float opacity,
                             int wake_key, int style_index) {
  if (!api || !api->draw_sprites) return;
  if (draw_offline_bike(api, L, b, pos, opacity, br_bike_get(b->bike_index)->ability, wake_key)) return;
  int32_t bike = b->bike_index >= 0 && b->bike_index < g_visual_count ? b->bike_index : 0;
  bike_sprite_load(api, bike);
  const br_bike_sprite *sprite = &g_bike_sprites[bike];
  if (sprite->state != 1 || !sprite->atlas || !sprite->width || !sprite->height) {
    /* no art for this bike (a mod without its own, or a file that will not load): the Regular
     * bike's art and layout */
    bike = 0;
    bike_sprite_load(api, bike);
    sprite = &g_bike_sprites[bike];
    if (sprite->state != 1 || !sprite->atlas || !sprite->width || !sprite->height) return;
  }

  /* K.a's assembly: both wheels first, on the wheel masses, then the body over them. After a crash
   * the wheels stay; only the body gives way (to the explosion, in the game). */
  const br_bike_visual *visual = bike_visual(bike);
  const int wheel = bike_wheel_slot(bike);
  const int style = wheel == 0 ? visual->wheel_style : 0;
  draw_wheel_sprite(api, L, wheel, style, pos[BR_FRONT], b->m[BR_FRONT].angle, opacity);
  draw_wheel_sprite(api, L, wheel, style, pos[BR_REAR], b->m[BR_REAR].angle, opacity);
  if (b->crashed) return;

  /* The body: cropped art K.P[type] wide, rotated with the wheelbase about the rider mass after the
   * (0, -0.11) + K.Q[type] offset. */
  const float radians = atan2f(pos[BR_FRONT].y - pos[BR_REAR].y, pos[BR_FRONT].x - pos[BR_REAR].x);
  const float dx = visual->offset_x;
  const float dy = -.11f + visual->offset_y;
  /* K.a draws from the game's body origin, then adds its .42 baseline. In
   * br_sim the rider mass already includes that baseline at spawn, so remove
   * it from the anchor before applying the game's transform. */
  const br_vec anchor = {pos[BR_RIDER].x, pos[BR_RIDER].y - .42f};
  const br_vec body = {anchor.x + dx * cosf(radians) - dy * sinf(radians),
                       anchor.y + .42f + dx * sinf(radians) + dy * cosf(radians)};
  /* A style's art, at the same pixel size as the bike's own (256 pixels to its picture's width) and moved by
   * the style's shift from it. */
  const br_bike_sprite *styled = NULL;
  if (style_index >= 0 && style_index < BR_STYLE_COUNT && visual->crop_w > 0.f && !bike_is_modded(bike) &&
      br_bike_get(bike)->game_type == kBikeStyles[style_index].type)
    styled = style_sprite(api, style_index);
  if (styled) {
    const br_bike_style *st = &kBikeStyles[style_index];
    const float pixel = visual->scale / (visual->crop_w * 256.f), along = st->shift_x * pixel, up = -st->shift_y * pixel;
    const ft_sprite_draw draw = {to_view(L, offset_turned(body, cosf(radians), sinf(radians), along, up)),
                                 {st->crop_w * pixel, st->crop_h * pixel}, radians, 0, {1.f, 1.f, 1.f, opacity}, {1.f, 1.f}};
    api->draw_sprites(styled->atlas, 5.0f, &draw, 1);
    return;
  }
  const float width = visual->scale;
  /* C0064y: height = K.P / crop width * crop height, the crop in texture fractions */
  const float height = visual->crop_w > 0.f && visual->crop_h > 0.f ? width * visual->crop_h / visual->crop_w
                                                                     : width * (float)sprite->height / (float)sprite->width;
  ft_sprite_draw draw = {to_view(L, body), {width, height}, radians, 0, {1.f, 1.f, 1.f, opacity}, {1.f, 1.f}};
  api->draw_sprites(sprite->atlas, 5.0f, &draw, 1);
}

/* The game's background (Ca.K.h): the sky (e0.c) fills the screen and stays put; over it two
 * strips of tiles, the far one (e0.b) at depth 16 and the near one (e0.a) at depth 6 (Ca.K.f), slide
 * past slower than the track and grow less with the zoom the further away they are.
 *
 * In the game's screen space ("root": y -1..1 bottom to top, x -aspect..aspect) a layer at depth D,
 * with the camera at (cx, cy) showing `half` above and below it, is scaled by s = D / (half + D - 1)
 * and shifted by (-cx / D, min(cy, half + bottom - 0.2) / D - 1 / s - cy / D), `bottom` being the
 * lowest line end. Its tiles are 2.8789062 * 2 * h/w high (h/w the art's shape in the atlas, ~2) and
 * 2.8789062 times that wide, laid from x = -width/2 of the track for as many as cover its width,
 * bottom edge at y 0 (kc.c). */
static void draw_map_background(const ft_engine_api *api, const ft_level *L) {
  if (!api || !L || !api->camera_get || !api->draw_sprites) return;
  /* a level of no world (a UCL, a file) is drawn with World 1's art, its track as well */
  const int atlas_index = map_atlas_for_world(L->world >= 1 ? L->world : 1);
  if (atlas_index < 0) return;
  map_atlas_load(api, atlas_index);
  const br_bike_sprite *atlas = &g_map_atlases[atlas_index];
  if (!atlas->atlas) return;
  ft_camera camera = {0};
  camera.struct_size = sizeof(camera);
  api->camera_get(&camera);
  const ft_rect view = camera.visible;
  if (view.w <= 0.f || view.h <= 0.f) return;
  const float unit = view.h * .5f; /* one root unit in view units */
  const float mid_x = view.x + view.w * .5f, mid_y = view.y + view.h * .5f;
  const float aspect = view.w / view.h;
  /* the camera in game space (to_view backwards) and how much it shows above and below */
  const float cx = mid_x + L->origin.x, cy = L->origin.y - mid_y, half = unit;
  const br_track *t = &L->track;
  const float track_w = t->max.x - t->min.x;

  ft_sprite_draw draws[1 + 2 * 64];
  uint32_t n = 0;
  draws[n++] = (ft_sprite_draw){{mid_x, mid_y}, {view.w, view.h}, 0.f, MAP_SPRITE_SKY, {1.f, 1.f, 1.f, 1.f}, {1.f, 1.f}};
  static const struct { float depth; uint32_t sprite; int crop; } layers[2] = {{16.f, MAP_SPRITE_FAR, 0}, {6.f, MAP_SPRITE_NEAR, 1}};
  static const float crop_hw[2] = {(.31347656f - .0009765625f) / (.8979492f - .001953125f),
                                   (.62695312f - .31445312f) / (.8979492f - .001953125f)};
  for (int l = 0; l < 2; ++l) {
    const float D = layers[l].depth;
    const float scale = D / (half + D - 1.f);
    float floor_y = half + t->min.y - .2f;
    if (cy < floor_y) floor_y = cy;
    const float shift_x = -cx / D, shift_y = floor_y / D - 1.f / scale - cy / D;
    const float tile_h = 2.8789062f * 2.f * crop_hw[layers[l].crop], tile_w = 2.8789062f * tile_h;
    const int tiles = (int)ceilf(track_w / tile_w);
    for (int k = 0; k < tiles && n < sizeof(draws) / sizeof(draws[0]); ++k) {
      const float left = (-track_w * .5f + k * tile_w + shift_x) * scale, right = left + tile_w * scale;
      if (right < -aspect || left > aspect) continue;
      const float bottom = shift_y * scale, top = (tile_h + shift_y) * scale;
      draws[n++] = (ft_sprite_draw){{mid_x + (left + right) * .5f * unit, mid_y - (top + bottom) * .5f * unit},
                                    {(right - left) * unit, (top - bottom) * unit}, 0.f, layers[l].sprite,
                                    {1.f, 1.f, 1.f, 1.f}, {1.f, 1.f}};
    }
  }
  api->draw_sprites(atlas->atlas, .1f, draws, n);
}

/* The finish (Ca.K.h, C0064y): a pole 0.18 wide standing 1.5 up from the finish point, and on it a
 * flag 2/3 wide waving through eight frames, 55 ms each in the game (which, checked once a frame at
 * 60 fps, changes every fourth frame). */
static void draw_finish_flag(const ft_engine_api *api, const ft_level *L) {
  if (!api || !L || !api->draw_sprites) return;
  const int atlas_index = map_atlas_for_world(L->world >= 1 ? L->world : 1);
  if (atlas_index < 0) return;
  map_atlas_load(api, atlas_index);
  const br_bike_sprite *atlas = &g_map_atlases[atlas_index];
  if (!atlas->atlas) return;
  const br_vec f = L->track.finish;
  const float pole_w = .18f, pole_h = pole_w * (kFlagCrop[0][3] - kFlagCrop[0][1]) / (kFlagCrop[0][2] - kFlagCrop[0][0]);
  const float flag_w = .6666667f, flag_h = flag_w * (kFlagCrop[1][3] - kFlagCrop[1][1]) / (kFlagCrop[1][2] - kFlagCrop[1][0]);
  const br_vec pole = {f.x, f.y + pole_h * .5f};
  const br_vec flag = {pole.x + flag_w * .5f + .018f, pole.y - flag_h * .5f + .6f};
  int32_t tick = 0;
  if (api->get_state) {
    ft_engine_state state;
    memset(&state, 0, sizeof(state));
    state.struct_size = sizeof(state);
    api->get_state(&state);
    tick = state.current_tick > 0 ? state.current_tick : 0;
  }
  const ft_sprite_draw draws[2] = {
      {to_view(L, pole), {pole_w, pole_h}, 0.f, MAP_SPRITE_POLE, {1.f, 1.f, 1.f, 1.f}, {1.f, 1.f}},
      {to_view(L, flag), {flag_w, flag_h}, 0.f, MAP_SPRITE_FLAG + (uint32_t)((tick / 4) % 8), {1.f, 1.f, 1.f, 1.f}, {1.f, 1.f}},
  };
  api->draw_sprites(atlas->atlas, 1.2f, draws, 2);
}

typedef struct br_track_mesh_builder {
  ft_vertex *vertices;
  uint32_t *indices;
  uint32_t vertex_count, vertex_capacity, index_count, index_capacity;
} br_track_mesh_builder;

static bool track_mesh_quad(br_track_mesh_builder *b, ft_vec2 p0, ft_vec2 p1, ft_vec2 p2, ft_vec2 p3,
                            ft_vec2 uv0, ft_vec2 uv1, ft_vec2 uv2, ft_vec2 uv3) {
  if (b->vertex_count + 4 > b->vertex_capacity) {
    uint32_t cap = b->vertex_capacity ? b->vertex_capacity * 2 : 256;
    while (cap < b->vertex_count + 4) cap *= 2;
    ft_vertex *v = (ft_vertex *)realloc(b->vertices, (size_t)cap * sizeof(*v));
    if (!v) return false;
    b->vertices = v; b->vertex_capacity = cap;
  }
  if (b->index_count + 6 > b->index_capacity) {
    uint32_t cap = b->index_capacity ? b->index_capacity * 2 : 384;
    while (cap < b->index_count + 6) cap *= 2;
    uint32_t *ix = (uint32_t *)realloc(b->indices, (size_t)cap * sizeof(*ix));
    if (!ix) return false;
    b->indices = ix; b->index_capacity = cap;
  }
  const uint32_t base = b->vertex_count;
  const ft_vec2 p[4] = {p0,p1,p2,p3}, uv[4] = {uv0,uv1,uv2,uv3};
  for (int i = 0; i < 4; ++i) {
    b->vertices[base + (uint32_t)i] = (ft_vertex){{p[i].x,p[i].y},{1.f,1.f,1.f},{uv[i].x,uv[i].y}};
  }
  const uint32_t idx[6] = {base,base+1,base+2,base+2,base+1,base+3};
  memcpy(b->indices + b->index_count, idx, sizeof(idx));
  b->vertex_count += 4; b->index_count += 6;
  return true;
}

static ft_mesh *track_mesh_finish(const ft_engine_api *api, br_track_mesh_builder *b) {
  ft_mesh *mesh = NULL;
  if (b->vertex_count && b->index_count && api->mesh_create)
    mesh = api->mesh_create(b->vertices, b->vertex_count, sizeof(ft_vertex), b->indices, b->index_count);
  free(b->vertices); free(b->indices);
  memset(b, 0, sizeof(*b));
  return mesh;
}

static bool track_points_equal(br_vec a, br_vec b) {
  return a.x == b.x && a.y == b.y;
}

/* Bike Race closes exposed ends with e0.M, a short rounded strip cap. */
static bool track_mesh_cap(br_track_mesh_builder *surface, const ft_level *L, br_vec a, br_vec b, bool at_start) {
  const float dx = b.x - a.x, dy = b.y - a.y;
  const float len = sqrtf(dx * dx + dy * dy);
  if (len < 1e-6f) return true;
  const br_vec tangent = {dx / len, dy / len};
  const br_vec normal = {-tangent.y * .07f, tangent.x * .07f};
  const br_vec width = {tangent.y * .2f, -tangent.x * .2f};
  const br_vec end = {tangent.x * .1f, tangent.y * .1f};
  br_vec p[4];
  if (at_start) {
    p[0] = (br_vec){a.x + normal.x - end.x, a.y + normal.y - end.y};
    p[1] = (br_vec){p[0].x + width.x, p[0].y + width.y};
    p[2] = (br_vec){a.x + normal.x + end.x, a.y + normal.y + end.y};
    p[3] = (br_vec){p[2].x + width.x, p[2].y + width.y};
  } else {
    p[0] = (br_vec){b.x + normal.x + end.x, b.y + normal.y + end.y};
    p[1] = (br_vec){p[0].x + width.x, p[0].y + width.y};
    p[2] = (br_vec){b.x + normal.x - end.x, b.y + normal.y - end.y};
    p[3] = (br_vec){p[2].x + width.x, p[2].y + width.y};
  }
  const float cap_u0=.2685547f, cap_v0=.95458984f;
  const float cap_u1=.2890625f, cap_v1=.9741211f;
  return track_mesh_quad(surface, to_view(L,p[0]), to_view(L,p[1]), to_view(L,p[2]), to_view(L,p[3]),
      (ft_vec2){cap_u0,cap_v0},(ft_vec2){cap_u0,cap_v1},
      (ft_vec2){cap_u1,cap_v0},(ft_vec2){cap_u1,cap_v1});
}

static ft_pipeline *track_pipeline_get(ft_game *game) {
  if (game->track_pipeline || game->track_pipeline_failed) return game->track_pipeline;
  game->track_pipeline = mesh_pipeline_load(game->engine, "track");
  game->track_pipeline_failed = game->track_pipeline == NULL;
  return game->track_pipeline;
}

static float track_lower_boundary(const br_track *track,int32_t skip,float x,float y) {
  float lower=-40.f;
  for(int32_t i=0;i<track->seg_count;i++){
    if(i==skip) continue;
    const br_seg *s=&track->segs[i];
    const float lo=fminf(s->a.x,s->b.x),hi=fmaxf(s->a.x,s->b.x);
    const float dx=s->b.x-s->a.x;
    if(x<lo-1e-5f||x>hi+1e-5f||fabsf(dx)<1e-6f) continue;
    const float u=(x-s->a.x)/dx;
    if(u<0.f||u>1.f) continue;
    const float hit=s->a.y+(s->b.y-s->a.y)*u;
    if(hit<y&&hit>lower) lower=hit;
  }
  return lower;
}

/* One column of wall-edge tiles (e0.N) down a cliff face, from the road end past the bottom of the
 * world, as p015jb.b.c builds it: 0.5 wide, 1.2 tall, a new tile every 1.15. `at_start` is the
 * run's left end (from its first segment), otherwise its right end (from its last). */
static bool track_post_column(br_track_mesh_builder *b, const ft_level *L, br_vec a, br_vec z, bool at_start) {
  const float dx=z.x-a.x, dy=z.y-a.y, len=sqrtf(dx*dx+dy*dy);
  if (len<1e-6f) return true;
  const br_vec n={-dy/len*.07f, dx/len*.07f};   /* the strip's inset, above the line */
  const br_vec w={dy/len*.2f, -dx/len*.2f};     /* (a - b) turned +90 deg: the strip's width */
  float x, top;
  if (at_start) {
    const float bottom_y=a.y+n.y+w.y;
    if (bottom_y>a.y+n.y) return true;
    x=fminf(a.x, a.x+n.x+w.x);
    top=fmaxf(a.y, bottom_y);
  } else {
    const float bottom_y=z.y+n.y+w.y;
    if (bottom_y>z.y+n.y) return true;
    x=fmaxf(z.x, z.x+n.x+w.x);
    top=fmaxf(z.y, bottom_y);
  }
  const float u_left=.9580078f, v_top=.4296875f, u_right=.9980469f, v_bottom=.56347656f;
  const float left=at_start ? x-.2f : x-.3f, right=at_start ? x+.3f : x+.2f;
  const float ul=at_start ? u_left : u_right, ur=at_start ? u_right : u_left; /* the right end is mirrored */
  for (; top>-54.f; top-=1.15f) {
    if (!track_mesh_quad(b, to_view(L,(br_vec){left,top}), to_view(L,(br_vec){right,top}),
                         to_view(L,(br_vec){left,top-1.2f}), to_view(L,(br_vec){right,top-1.2f}),
                         (ft_vec2){ul,v_top}, (ft_vec2){ur,v_top}, (ft_vec2){ul,v_bottom}, (ft_vec2){ur,v_bottom}))
      return false;
  }
  return true;
}

/* p015jb.b: where a run of joined segments ends on ground (a segment with dirt under it: not type 2
 * or 3, the floating pieces, and running left to right), the dirt ends in a cliff face and gets an
 * edge column (worlds 1-10). A run needs two strip pieces and ends more than 0.15 apart. Checked
 * against the game's own zoomed-out World 1 Level 2: edges at both sides of every gap and at the
 * seam under the loop, none on the loop itself. */
static bool track_posts_build(br_track_mesh_builder *posts, const ft_level *L) {
  const br_track *t=&L->track;
  if (L->track_visual_count != t->seg_count || L->world < 1 || L->world > 10) return true;
  int32_t start=0;
  while (start < t->seg_count) {
    int32_t end=start, pieces=0;
    for (;;) {
      const br_seg *s=&t->segs[end];
      const float len=sqrtf((s->b.x-s->a.x)*(s->b.x-s->a.x)+(s->b.y-s->a.y)*(s->b.y-s->a.y));
      pieces += len>.4f ? (int32_t)ceilf(len/.4f) : 1;
      if (end+1 >= t->seg_count || !track_points_equal(s->b, t->segs[end+1].a)) break;
      ++end;
    }
    const br_seg *first=&t->segs[start], *last=&t->segs[end];
    const float gx=last->b.x-first->a.x, gy=last->b.y-first->a.y;
    if (pieces >= 2 && gx*gx+gy*gy > .0225f) {
      const br_track_visual *vf=&L->track_visual[start], *vl=&L->track_visual[end];
      const bool ground_first=vf->type != 2 && vf->type != 3 && first->a.x <= first->b.x;
      const bool ground_last=vl->type != 2 && vl->type != 3 && last->a.x <= last->b.x;
      if (ground_first && !track_post_column(posts, L, first->a, first->b, true)) return false;
      if (ground_last && !track_post_column(posts, L, last->a, last->b, false)) return false;
    }
    start=end+1;
  }
  return true;
}

static bool track_mesh_build(const ft_engine_api *api, const ft_level *L) {
  br_track_mesh_builder surface = {0}, below = {0}, posts = {0};
  const br_track *t = &L->track;
  /* e0.L is the yellow road rectangle inside the world's bikerace_textura
   * atlas. Keep these normalized atlas coordinates: Android samples this same
   * rectangle directly from the full texture. */
  const float track_u0=.2915039f, track_v0=.95458984f;
  const float track_u1=.48779297f, track_v1=.9741211f;
  /* C0064y's yellow/pro road path uses this exact strip width and inset. */
  const float track_width=.2f, track_offset=.07f;
  const float track_period=(track_u1-track_u0)*13.f;
  float track_distance=0.f;
  /* p015jb.b draws the road as one GL triangle strip. Where a segment starts exactly where the last
   * one ended, the strip carries on: the two triangles from the last piece's end edge to the next
   * piece's start edge fill the wedge at the corner. Only a gap breaks the strip (and gets caps). */
  bool have_prev=false;
  ft_vec2 prev_top={0},prev_bottom={0};
  float prev_u=0.f;
  for (int32_t i=0;i<t->seg_count;i++) {
    const br_seg *s=&t->segs[i];
    const br_track_visual *visual = L->track_visual_count == t->seg_count ? &L->track_visual[i] : NULL;
    const br_vec source_a = visual ? visual->a : s->a;
    const br_vec source_b = visual ? visual->b : s->b;
    const bool joined_prev = i > 0 && track_points_equal(t->segs[i-1].b, source_a);
    if (!joined_prev) have_prev=false;
    const ft_vec2 a=to_view(L,s->a), z=to_view(L,s->b);
    const float dx=z.x-a.x,dy=z.y-a.y,len=sqrtf(dx*dx+dy*dy);
    if (len<1e-6f) continue;
    /* p015jb.b builds its strip normal from (a - b), then rotates that vector
     * by +90 degrees. Transforming that exact normal into the y-down view is
     * (-dy_view, dx_view); using the forward tangent would put the narrow road
     * strip on the soil side of the collision line. */
    const ft_vec2 n={-dy/len,dx/len};
    const ft_vec2 o={n.x*track_width,n.y*track_width};
    /* Java sets u = e0.L.left + travelled/13 and cuts each strip at e0.L's
     * right edge. Keep the UVs in the original atlas rectangle. */
    float consumed=0.f;
    while(consumed<len-1e-6f) {
      float phase=fmodf(track_distance,track_period);
      if(phase<0.f) phase+=track_period;
      /* p015jb.a also cuts yellow-road segments at 0.4 world units. */
      float piece=fminf(0.4f,fminf(len-consumed,track_period-phase));
      if(piece<1e-6f) { track_distance+=1e-5f; continue; }
      const float t0=consumed/len,t1=(consumed+piece)/len;
      const ft_vec2 c0={a.x+dx*t0,a.y+dy*t0},c1={a.x+dx*t1,a.y+dy*t1};
      const ft_vec2 base0={c0.x-n.x*track_offset,c0.y-n.y*track_offset};
      const ft_vec2 base1={c1.x-n.x*track_offset,c1.y-n.y*track_offset};
      const float u0=track_u0+phase/13.f,u1=u0+piece/13.f;
      const ft_vec2 bottom0={base0.x+o.x,base0.y+o.y}, bottom1={base1.x+o.x,base1.y+o.y};
      /* the strip's joining triangles: (last top, last bottom, this top) and (last bottom, this
       * top, this bottom), textured at the last piece's end u and this piece's start u */
      if(have_prev && !track_mesh_quad(&surface,prev_top,prev_bottom,base0,bottom0,
          (ft_vec2){prev_u,track_v0},(ft_vec2){prev_u,track_v1},(ft_vec2){u0,track_v0},(ft_vec2){u0,track_v1})) goto fail;
      if(!track_mesh_quad(&surface,base0,bottom0,base1,bottom1,
          (ft_vec2){u0,track_v0},(ft_vec2){u0,track_v1},(ft_vec2){u1,track_v0},(ft_vec2){u1,track_v1})) goto fail;
      have_prev=true; prev_top=base1; prev_bottom=bottom1; prev_u=u1;
      consumed+=piece;
      track_distance+=piece;
    }
    /* Match p015jb.b: a disconnected strip start/end gets the atlas cap e0.M.
     * Exact point equality is intentional; that is how the game classifies a
     * joined segment in p013hc.b.c(). */
    if (i == 0 || !track_points_equal(t->segs[i-1].b, source_a))
      if (!track_mesh_cap(&surface, L, source_a, source_b, true)) goto fail;
    if (i + 1 == t->seg_count || !track_points_equal(source_b, t->segs[i+1].a))
      if (!track_mesh_cap(&surface, L, source_a, source_b, false)) goto fail;

    /* p015jb.a prepares the exact dirt-side corners in C0045e.c/d. Use those
     * values and its segment-type exclusions when the APK import supplied
     * them. This replaces the old per-x guess that produced mismatched walls
     * at ramps and discontinuities. */
    /* C0064y draws dirt only in worlds 1-10 (and levels of no world, such as UCLs), skips type-4
     * segments narrower than 0.08, and one sliver of World 4 Level 8 it lists by hand. */
    const float seg_w = s->b.x - s->a.x;
    const bool dirt_here = (L->world < 1 || L->world <= 10) &&
                           !(visual && visual->type == 4 && seg_w < .08f) &&
                           !(visual && L->world == 4 && L->level == 7 && visual->type == 1 && seg_w <= .0155f && seg_w > .013f);
    if (!dirt_here) {
      /* no dirt under this segment */
    } else if (visual) {
      if (visual->dirt_side) {
        const ft_vec2 ca=to_view(L,visual->c), cb=to_view(L,visual->d);
        if(!track_mesh_quad(&below,a,ca,z,cb,(ft_vec2){s->a.x/3.f,s->a.y*(2.f/3.f)},
            (ft_vec2){visual->c.x/3.f,visual->c.y*(2.f/3.f)},
            (ft_vec2){s->b.x/3.f,s->b.y*(2.f/3.f)},
            (ft_vec2){visual->d.x/3.f,visual->d.y*(2.f/3.f)})) goto fail;
      }
    } else {
      const float lower_a=track_lower_boundary(t,i,s->a.x,s->a.y), lower_b=track_lower_boundary(t,i,s->b.x,s->b.y);
      const ft_vec2 ca=to_view(L,(br_vec){s->a.x,lower_a}), cb=to_view(L,(br_vec){s->b.x,lower_b});
      if(!track_mesh_quad(&below,a,ca,z,cb,(ft_vec2){s->a.x/3.f,s->a.y*(2.f/3.f)},
          (ft_vec2){s->a.x/3.f,lower_a*(2.f/3.f)},(ft_vec2){s->b.x/3.f,s->b.y*(2.f/3.f)},
          (ft_vec2){s->b.x/3.f,lower_b*(2.f/3.f)})) goto fail;
    }
  }
  if (!track_posts_build(&posts, L)) goto fail;
  ((ft_level *)L)->track_surface_mesh=track_mesh_finish(api,&surface);
  ((ft_level *)L)->track_backdrop_mesh=track_mesh_finish(api,&below);
  ((ft_level *)L)->track_post_mesh=track_mesh_finish(api,&posts);
  ((ft_level *)L)->track_mesh_ready=true;
  return true;
fail:
  free(surface.vertices);free(surface.indices);free(below.vertices);free(below.indices);
  free(posts.vertices);free(posts.indices);return false;
}

/* The game's look with Solid Ground off (C0064y: the pro assets off, or the remote config
 * use_pro_version_assets false): p015jb.b with c false, width 0.05 (layer 0; the 0.1 layer 1 is never
 * shown in play) and the world atlas's thin red patch e0.K. Each segment gets the whole patch across
 * its length (u e0.K.left to right), from the line itself (no 0.07 inset) 0.05 out on the side the
 * game's normal (a - b turned +90 degrees) points to; no end caps, no dirt, no wall posts. Joined
 * segments carry the triangle strip on, as in the pro road. */
static bool track_classic_build(const ft_engine_api *api, const ft_level *L) {
  br_track_mesh_builder strip = {0};
  const br_track *t = &L->track;
  const float k_u0 = .001953125f, k_v0 = .94384766f, k_u1 = .008300781f, k_v1 = .99560547f;
  const float width = .05f;
  bool have_prev = false;
  ft_vec2 prev_top = {0}, prev_bottom = {0};
  for (int32_t i = 0; i < t->seg_count; i++) {
    const br_seg *s = &t->segs[i];
    if (!(i > 0 && track_points_equal(t->segs[i - 1].b, s->a))) have_prev = false;
    const ft_vec2 a = to_view(L, s->a), z = to_view(L, s->b);
    const float dx = z.x - a.x, dy = z.y - a.y, len = sqrtf(dx * dx + dy * dy);
    if (len < 1e-6f) continue;
    const ft_vec2 o = {-dy / len * width, dx / len * width};
    const ft_vec2 a2 = {a.x + o.x, a.y + o.y}, z2 = {z.x + o.x, z.y + o.y};
    if (have_prev && !track_mesh_quad(&strip, prev_top, prev_bottom, a, a2, (ft_vec2){k_u1, k_v0}, (ft_vec2){k_u1, k_v1},
                                      (ft_vec2){k_u0, k_v0}, (ft_vec2){k_u0, k_v1}))
      goto fail;
    if (!track_mesh_quad(&strip, a, a2, z, z2, (ft_vec2){k_u0, k_v0}, (ft_vec2){k_u0, k_v1}, (ft_vec2){k_u1, k_v0},
                         (ft_vec2){k_u1, k_v1}))
      goto fail;
    have_prev = true;
    prev_top = z, prev_bottom = z2;
  }
  ((ft_level *)L)->track_classic_mesh = track_mesh_finish(api, &strip);
  ((ft_level *)L)->track_classic_ready = true;
  return true;
fail:
  free(strip.vertices);
  free(strip.indices);
  return false;
}

static void draw_track(ft_game *game, const ft_engine_api *api, const ft_level *L, bool render_track_asset, bool render_hitboxes) {
  const br_track *t = &L->track;
  ft_camera camera = {0};
  camera.struct_size = sizeof(camera);
  api->camera_get(&camera);
  /* visible.x is in view units; convert the culling window back to game x */
  const float x0 = camera.visible.x + L->origin.x - 1.f, x1 = camera.visible.x + camera.visible.w + L->origin.x + 1.f;
  const ft_color line = {1.0f, 1.0f, 1.0f, 1.0f};
  const ft_color end = {0.5f, 0.5f, 0.5f, 1.0f};
  const int texture_world=L->world>0?L->world:1;
  if (render_track_asset) track_texture_load(api,texture_world);
  const br_bike_sprite *ground=&g_track_textures[(texture_world-1)%6];
  const int atlas_index=map_atlas_for_world(texture_world);
  if (render_track_asset && atlas_index>=0) map_atlas_load(api,atlas_index);
  const br_bike_sprite *road=atlas_index>=0?&g_map_atlases[atlas_index]:NULL;
  /* The road surface and its dirt underside are separate game assets. A map
   * atlas can be present even when the matching pista_mundo image is missing
   * (and vice versa), so don't gate the yellow strip on the backdrop image. */
  if (render_track_asset && !game->render_solid_ground && api->draw_mesh && road && road->texture) {
    /* Solid Ground off: only the thin red strips */
    ft_level *mutable_level = (ft_level *)L;
    ft_pipeline *pipeline = track_pipeline_get((ft_game *)game);
    if (pipeline && !mutable_level->track_classic_ready && !mutable_level->track_mesh_failed && !track_classic_build(api, L))
      mutable_level->track_mesh_failed = true;
    if (pipeline && mutable_level->track_classic_mesh) {
      const ft_rect visible = camera.visible;
      ft_texture *textures[] = {road->texture};
      api->draw_mesh(pipeline, .8f, mutable_level->track_classic_mesh, textures, 1, &visible, sizeof(visible));
    }
  } else if (render_track_asset && api->draw_mesh && ((road && road->texture) || ground->texture)) {
    ft_game *mutable_game = (ft_game *)game;
    ft_level *mutable_level = (ft_level *)L;
    ft_pipeline *pipeline = track_pipeline_get(mutable_game);
    if (pipeline && !mutable_level->track_mesh_ready && !mutable_level->track_mesh_failed && !track_mesh_build(api, L)) {
      mutable_level->track_mesh_failed = true;
      if (api->log) api->log(FT_LOG_ERROR, "BikeRace", "Not enough memory to build this track's art: only its lines are drawn.");
    }
    if (pipeline && mutable_level->track_mesh_ready) {
      const ft_rect visible = camera.visible;
      if (ground->texture && mutable_level->track_backdrop_mesh) {
        ft_texture *backdrop_textures[] = {ground->texture};
        api->draw_mesh(pipeline, .7f, mutable_level->track_backdrop_mesh, backdrop_textures, 1, &visible, sizeof(visible));
      }
      if (road && road->texture && mutable_level->track_post_mesh) {
        /* the game draws the wall edges first, then the road over them */
        ft_texture *post_textures[] = {road->texture};
        api->draw_mesh(pipeline, .79f, mutable_level->track_post_mesh, post_textures, 1, &visible, sizeof(visible));
      }
      if (road && road->texture && mutable_level->track_surface_mesh) {
        ft_texture *road_textures[] = {road->texture};
        api->draw_mesh(pipeline, .8f, mutable_level->track_surface_mesh, road_textures, 1, &visible, sizeof(visible));
      }
    }
  }
  for (int32_t i = 0; i < t->seg_count; ++i) {
    const br_seg *s = &t->segs[i];
    const float lo = s->a.x < s->b.x ? s->a.x : s->b.x, hi = s->a.x < s->b.x ? s->b.x : s->a.x;
    if (hi < x0 || lo > x1) continue;
    if (render_hitboxes) {
      api->draw_line(1.f, to_view(L, s->a), to_view(L, s->b), line, W_THIN);
      api->draw_circle(1.1f, to_view(L, s->a), 0.008f, end, 6);
      api->draw_circle(1.1f, to_view(L, s->b), 0.008f, end, 6);
    }
  }
  if (render_track_asset) draw_finish_flag(api, L);
  /* Finish condition: the rider point must be right of AND above this point. */
  if (render_hitboxes || !render_track_asset) {
    const ft_color finish = {0.0f, 1.0f, 0.0f, 1.0f};
    api->draw_line(1.5f, to_view(L, t->finish), to_view(L, (br_vec){t->finish.x, t->finish.y + 2.f}), finish, W_MED);
    api->draw_line(1.5f, to_view(L, t->finish), to_view(L, (br_vec){t->finish.x + 2.f, t->finish.y}), finish, W_MED);
  }
  /* the start point, a hitbox-view marker */
  if (render_hitboxes) draw_cross(api, L, 1.5f, t->start, 0.05f, (ft_color){0.0f, 1.0f, 1.0f, 1.0f});
  /* Out of level: the rider point crashes past these lines (frame_end in br_sim.c), filled from there to
   * the edges of the view. There is no limit upwards, so the sides run to the top of the view. */
  if (render_hitboxes) {
    const ft_vec2 left = to_view(L, (br_vec){t->min.x - 1.f, t->min.y - 0.5f});
    const ft_vec2 right = to_view(L, (br_vec){t->max.x + 1.f, t->min.y - 0.5f});
    const float top = camera.visible.y - 1.f;
    const ft_color limit = {kHead.r, kHead.g, kHead.b, 0.3f}; /* faint */
    api->draw_line(1.5f, left, right, limit, W_MED);
    if (top < left.y) {
      api->draw_line(1.5f, left, (ft_vec2){left.x, top}, limit, W_MED);
      api->draw_line(1.5f, right, (ft_vec2){right.x, top}, limit, W_MED);
    }
    const ft_color out = {kHead.r, kHead.g, kHead.b, 0.12f};
    const float x_lo = camera.visible.x - 1.f, x_hi = camera.visible.x + camera.visible.w + 1.f;
    const float bottom = camera.visible.y + camera.visible.h + 1.f;
    const float in_lo = fmaxf(left.x, x_lo), in_hi = fminf(right.x, x_hi), floor_y = fmaxf(left.y, top);
    if (left.x > x_lo) api->draw_rect(1.4f, (ft_vec2){x_lo, top}, (ft_vec2){fminf(left.x, x_hi) - x_lo, bottom - top}, out);
    if (right.x < x_hi) api->draw_rect(1.4f, (ft_vec2){fmaxf(right.x, x_lo), top}, (ft_vec2){x_hi - fmaxf(right.x, x_lo), bottom - top}, out);
    if (in_hi > in_lo && bottom > floor_y) api->draw_rect(1.4f, (ft_vec2){in_lo, floor_y}, (ft_vec2){in_hi - in_lo, bottom - floor_y}, out);
  }
}

/* Collision shapes exactly as the physics uses them. */
static void draw_bike(const ft_engine_api *api, const ft_level *L, const br_bike *b, const br_vec pos[BR_MASS_COUNT], float opacity,
                      bool render_game_assets, bool render_hitboxes, int wake_key, int style_index) {
  const br_bike_params *params = br_bike_get(b->bike_index);
  /* The phase bike fades while it phases, as in Bike Race Deluxe (MaxAbilities.color). */
  if (params->ability == BR_ABILITY_PHASE && b->ability_on) opacity *= 0.22f;
  /* the Phase Monster Plane bike is solid until it phases */
  if ((params->ability == BR_ABILITY_PHASE_MONSTER_PLANE || params->ability == BR_ABILITY_PHASE_MAGNET_PLANE) && b->ability_on) opacity *= 0.35f;
  const float front_r = br_bike_wheel_radius(params, true), rear_r = br_bike_wheel_radius(params, false);
  const float crash_r = params->tuned ? params->tune.crash_radius : 0.05f;
  const ft_color spring = {kSpring.r, kSpring.g, kSpring.b, opacity};
  const ft_color wheel_air = {kWheelAir.r, kWheelAir.g, kWheelAir.b, opacity};
  const ft_color wheel_ground = {kWheelGround.r, kWheelGround.g, kWheelGround.b, opacity};
  const ft_color crash = {kHead.r, kHead.g, kHead.b, opacity};
  /* The connecting lines at half opacity, so the rings stay the main shapes. */
  const ft_color crash_line = {crash.r, crash.g, crash.b, 0.5f * opacity};
  const ft_color wheelbase = {spring.r, spring.g, spring.b, 0.5f * opacity};

  if (render_game_assets) draw_bike_sprite(api, L, b, pos, opacity, wake_key, style_index);
  if (!render_hitboxes) return;
  api->draw_line(5.1f, to_view(L, pos[BR_REAR]), to_view(L, pos[BR_FRONT]), wheelbase, W_THIN);
  if (!b->crashed) {
    /* Rider-to-wheel lines: a track segment crossing either one is a crash. */
    api->draw_line(5.f, to_view(L, pos[BR_RIDER]), to_view(L, pos[BR_REAR]), crash_line, W_THIN);
    api->draw_line(5.f, to_view(L, pos[BR_RIDER]), to_view(L, pos[BR_FRONT]), crash_line, W_THIN);
  }
  draw_ring(api, L, 6.f, pos[BR_FRONT], front_r, b->front_touch ? wheel_ground : wheel_air);
  draw_ring(api, L, 6.f, pos[BR_REAR], rear_r, b->rear_touch ? wheel_ground : wheel_air);
  draw_cross(api, L, 6.1f, pos[BR_FRONT], 0.02f, wheel_air);
  draw_cross(api, L, 6.1f, pos[BR_REAR], 0.02f, wheel_air);
  /* Crash radius around the rider point (0.05). */
  draw_ring(api, L, 6.f, pos[BR_RIDER], crash_r, b->crashed ? spring : crash);
  draw_cross(api, L, 6.1f, pos[BR_RIDER], 0.015f, b->crashed ? spring : crash);
}

/* The phone, seen from the front: a landscape rectangle in the screen's top right corner, turned by
 * the tilt input (+ is the phone turned left, counterclockwise). Sized from the visible height so it
 * is the same on screen at any zoom. */
static void draw_tilt_indicator(const ft_engine_api *api, float tilt_deg) {
  if (!api || !api->camera_get || !api->draw_polygon_smooth || !api->draw_polyline_smooth) return;
  ft_camera camera = {0};
  camera.struct_size = sizeof(camera);
  api->camera_get(&camera);
  const ft_rect view = camera.visible;
  if (view.w <= 0.f || view.h <= 0.f) return;
  const float hw = view.h * .09f, hh = hw * .5f; /* half width and height, 2:1 */
  const float radius = sqrtf(hw * hw + hh * hh);  /* room for any angle */
  const float margin = view.h * .03f;
  const ft_vec2 c = {view.x + view.w - margin - radius, view.y + margin + radius};
  /* the view is y-down: turning counterclockwise on screen by a */
  const float a = tilt_deg * .01745329252f, ca = cosf(a), sa = sinf(a);
  const ft_vec2 local[4] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
  ft_vec2 pts[4];
  for (int i = 0; i < 4; ++i)
    pts[i] = (ft_vec2){c.x + local[i].x * ca + local[i].y * sa, c.y - local[i].x * sa + local[i].y * ca};
  const ft_vec2 level[2] = {{c.x - radius, c.y}, {c.x + radius, c.y}};
  api->draw_polyline_smooth(20.f, level, 2, (ft_color){1.f, 1.f, 1.f, .25f}, view.h * .003f, false);
  api->draw_polygon_smooth(20.1f, pts, 4, (ft_color){0.f, 0.f, 0.f, .45f});
  api->draw_polyline_smooth(20.2f, pts, 4, (ft_color){1.f, 1.f, 1.f, .9f}, view.h * .004f, true);

  /* Under it, a bar from left to right with a mark where the mouse is while recording (in degrees,
   * not limited to +-30, so a mouse moved past the limit shows how far past), or else where the tilt
   * is. The bar spans +-45 with notches at +-30 and 0; + is on the left, the way the phone turns. */
  float mark = tilt_deg;
  const bool mouse = api->recording_mouse_axis && api->recording_mouse_axis(&mark);
  const float span = 45.f, bar_y = c.y + radius + view.h * .025f, notch = view.h * .008f, line = view.h * .003f;
  const ft_vec2 bar[2] = {{c.x - radius, bar_y}, {c.x + radius, bar_y}};
  api->draw_polyline_smooth(20.f, bar, 2, (ft_color){1.f, 1.f, 1.f, .45f}, line, false);
  static const float kNotches[3] = {-30.f, 0.f, 30.f};
  for (int i = 0; i < 3; ++i) {
    const float x = c.x - kNotches[i] / span * radius;
    const ft_vec2 n[2] = {{x, bar_y - notch}, {x, bar_y + notch}};
    api->draw_polyline_smooth(20.f, n, 2, (ft_color){1.f, 1.f, 1.f, .45f}, line, false);
  }
  const bool past_limit = fabsf(mark) > 30.f;
  const float shown = mark > span ? span : mark < -span ? -span : mark;
  const float x = c.x - shown / span * radius;
  const ft_vec2 m[2] = {{x, bar_y - notch * 2.2f}, {x, bar_y + notch * 2.2f}};
  const ft_color col = !mouse ? (ft_color){1.f, 1.f, 1.f, .5f} : past_limit ? (ft_color){1.f, .6f, .2f, 1.f} : (ft_color){.45f, .85f, 1.f, 1.f};
  api->draw_polyline_smooth(20.3f, m, 2, col, view.h * .005f, false);
}

/* ---- overlay text ----
 *
 * The UI's font as sprites, one per character: the engine's draw_text goes to the editor's UI, which videos
 * do not have. Two sizes, so both the timer and the small labels are close to the size they are drawn at. */
typedef struct overlay_font {
  const char *chars; /* its characters, at most 64 */
  float outline;    /* width of a black edge around them, in pixels; 0 for none */
  float pixels;     /* the size it is made at, as ImGui counts it: ascent to descent */
  int state;        /* 0 not made, 1 ready, -1 no font */
  ft_texture *texture;
  ft_atlas *atlas;
  float cell_w, cell_h; /* each sprite, in pixels */
  float base, cap;      /* the baseline, from the top of a sprite, and the height of a capital */
  float advance[64];
} overlay_font;

enum { FONT_LABEL, FONT_TIMER };
static overlay_font g_overlay_fonts[2] = {{.chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", .pixels = 48.f},
                                          {.chars = "0123456789.s", .pixels = 112.f, .outline = 2.5f}};
#define GLYPH_PAD 5 /* around a glyph in its cell, in pixels */

static bool overlay_font_load(const ft_engine_api *engine, overlay_font *font) {
  if (font->state) return font->state > 0;
  font->state = -1;
  if (!engine->resolve_data_path || !engine->read_file || !engine->texture_create || !engine->atlas_create || !engine->draw_sprites) return false;
  char path[1024];
  engine->resolve_data_path("../../fonts/Roboto-SemiBold.ttf", path, sizeof(path));
  void *file = NULL;
  size_t size = 0;
  if (!engine->read_file(path, &file, &size) || !file) return false;
  uint8_t *pixels = NULL;
  const int count = (int)strlen(font->chars);
  stbtt_fontinfo info;
  if (size > 0 && stbtt_InitFont(&info, (const unsigned char *)file, stbtt_GetFontOffsetForIndex((const unsigned char *)file, 0))) {
    const float scale = stbtt_ScaleForPixelHeight(&info, font->pixels);
    int ascent, descent, line_gap, widest = 0, x0, y0, x1, y1;
    stbtt_GetFontVMetrics(&info, &ascent, &descent, &line_gap);
    for (int i = 0; i < count; ++i) {
      int advance, bearing;
      stbtt_GetCodepointHMetrics(&info, font->chars[i], &advance, &bearing);
      stbtt_GetCodepointBitmapBox(&info, font->chars[i], scale, scale, &x0, &y0, &x1, &y1);
      font->advance[i] = (float)advance * scale;
      if (x1 - (x0 < 0 ? x0 : 0) > widest) widest = x1 - (x0 < 0 ? x0 : 0);
    }
    stbtt_GetCodepointBitmapBox(&info, 'H', scale, scale, &x0, &y0, &x1, &y1);
    font->cap = (float)(y1 - y0);
    const int base = (int)ceilf((float)ascent * scale) + GLYPH_PAD;
    const int cw = widest + 2 * GLYPH_PAD, ch = base + (int)ceilf(-(float)descent * scale) + GLYPH_PAD, stride = cw * count;
    uint8_t *cover = (uint8_t *)calloc((size_t)stride, (size_t)ch);
    pixels = (uint8_t *)malloc((size_t)stride * (size_t)ch * 4u);
    ft_sprite_rect rects[64];
    for (int i = 0; cover && i < count; ++i) {
      rects[i] = (ft_sprite_rect){(uint32_t)(i * cw), 0, (uint32_t)cw, (uint32_t)ch};
      stbtt_GetCodepointBitmapBox(&info, font->chars[i], scale, scale, &x0, &y0, &x1, &y1);
      const int left = GLYPH_PAD + (x0 < -GLYPH_PAD ? -GLYPH_PAD : x0), top = base + y0;
      if (x1 > x0 && y1 > y0 && top >= 0 && top + y1 - y0 <= ch && left + x1 - x0 <= cw)
        stbtt_MakeCodepointBitmap(&info, cover + (size_t)top * (size_t)stride + i * cw + left, x1 - x0, y1 - y0, stride, scale, scale, font->chars[i]);
    }
    if (cover && pixels) {
      for (size_t i = 0; i < (size_t)stride * (size_t)ch; ++i) {
        /* the black edge: how near the letter comes to this pixel */
        const int x = (int)(i % (size_t)stride), y = (int)(i / (size_t)stride), reach = (int)ceilf(font->outline);
        float edge = 0.f;
        for (int dy = -reach; reach && dy <= reach; ++dy)
          for (int dx = -reach; dx <= reach; ++dx) {
            if (x + dx < 0 || x + dx >= stride || y + dy < 0 || y + dy >= ch) continue;
            float near = font->outline + .5f - sqrtf((float)(dx * dx + dy * dy));
            near = (near > 1.f ? 1.f : near) * (float)cover[(y + dy) * stride + x + dx];
            if (near > edge) edge = near;
          }
        /* the white letter over it */
        const float letter = (float)cover[i], alpha = letter + edge * (1.f - letter / 255.f);
        memset(pixels + i * 4, font->outline > 0.f ? (alpha > 0.f ? (int)(255.f * letter / alpha) : 0) : 255, 3);
        pixels[i * 4 + 3] = (uint8_t)(alpha > 255.f ? 255.f : alpha);
      }
      const ft_texture_desc td = {sizeof(td), pixels, (uint32_t)stride, (uint32_t)ch, 1, FT_TEXTURE_RGBA8, false, true, false};
      font->texture = engine->texture_create(&td);
      const ft_atlas_desc ad = {sizeof(ad), font->texture, rects, (uint32_t)count, 256};
      if (font->texture) font->atlas = engine->atlas_create(&ad);
      font->cell_w = (float)cw;
      font->cell_h = (float)ch;
      font->base = (float)base;
      if (font->atlas) font->state = 1;
    }
    free(cover);
  }
  free(pixels);
  engine->free_file_data(file);
  return font->state > 0;
}

static void overlay_fonts_destroy(const ft_engine_api *engine) {
  for (int i = 0; i < 2; ++i) {
    overlay_font *font = &g_overlay_fonts[i];
    if (font->atlas && engine->atlas_destroy) engine->atlas_destroy(font->atlas);
    if (font->texture && engine->texture_destroy) engine->texture_destroy(font->texture);
    font->atlas = NULL;
    font->texture = NULL;
    font->state = 0;
  }
}

/* `text` centred on `c` (its capitals, up and down), the font `size` high. */
static void draw_overlay_text(const ft_engine_api *api, float z, int which, ft_vec2 c, float size, ft_color color, const char *text) {
  overlay_font *font = &g_overlay_fonts[which];
  if (!overlay_font_load(api, font)) return;
  const float u = size / font->pixels;
  ft_sprite_draw draws[32];
  uint32_t n = 0;
  float width = 0.f;
  for (const char *p = text, *at; *p; ++p)
    if ((at = strchr(font->chars, *p)) != NULL) width += font->advance[at - font->chars] * u;
  float x = c.x - width * .5f;
  const float y = c.y + (font->cap * .5f - font->base + font->cell_h * .5f) * u;
  for (; *text && n < 32; ++text) {
    const char *at = strchr(font->chars, *text);
    if (!at) continue;
    const ptrdiff_t i = at - font->chars;
    draws[n++] = (ft_sprite_draw){{x + (font->cell_w * .5f - GLYPH_PAD) * u, y}, {font->cell_w * u, font->cell_h * u}, 0.f, (uint32_t)i, color, {1.f, 1.f}};
    x += font->advance[i] * u;
  }
  if (n) api->draw_sprites(font->atlas, z, draws, n);
}

static bool overlay_view(const ft_engine_api *api, ft_rect *view) {
  if (!api->camera_get || !api->draw_polygon_smooth || !api->draw_polyline_smooth) return false;
  ft_camera camera = {0};
  camera.struct_size = sizeof(camera);
  api->camera_get(&camera);
  *view = camera.visible;
  return view->w > 0.f && view->h > 0.f;
}

/* A key in the tilt indicator's look: see-through black in a white frame, filled white while held. */
static void draw_input_key(const ft_engine_api *api, float view_h, ft_rect r, const char *label, bool on) {
  const ft_vec2 box[4] = {{r.x, r.y}, {r.x + r.w, r.y}, {r.x + r.w, r.y + r.h}, {r.x, r.y + r.h}};
  api->draw_polygon_smooth(20.1f, box, 4, on ? (ft_color){1.f, 1.f, 1.f, .9f} : (ft_color){0.f, 0.f, 0.f, .45f});
  api->draw_polyline_smooth(20.2f, box, 4, (ft_color){1.f, 1.f, 1.f, .9f}, view_h * .004f, true);
  draw_overlay_text(api, 20.3f, FONT_LABEL, (ft_vec2){r.x + r.w * .5f, r.y + r.h * .5f}, r.h * .62f,
                    on ? (ft_color){.1f, .1f, .1f, 1.f} : (ft_color){1.f, 1.f, 1.f, 1.f}, label);
}

/* Brake and gas side by side in the top right corner (under the tilt indicator when that is shown), lit
 * while held. Under them the ability inputs, only those the bike has. */
static void draw_inputs(const ft_engine_api *api, const ft_world *w, bool below_tilt) {
  ft_rect view;
  if (!overlay_view(api, &view)) return;
  const float width = view.h * .2012f, margin = view.h * .03f, gap = view.h * .008f, h = view.h * .04f; /* as wide as the tilt indicator */
  const float half = (width - gap) * .5f, x = view.x + view.w - margin - width;
  float y = view.y + margin + (below_tilt ? width + view.h * .06f : 0.f);
  draw_input_key(api, view.h, (ft_rect){x, y, half, h}, "Brake", w->held >> IN_BRAKE & 1);
  draw_input_key(api, view.h, (ft_rect){x + half + gap, y, half, h}, "Gas", w->held >> IN_THROTTLE & 1);
  const uint8_t ability = br_bike_get(w->bike.bike_index)->ability;
  if (!br_ability_uses_input(ability)) return;
  y += h + gap;
  const bool two = br_ability_uses_input2(ability);
  const char *power = br_ability_monster(ability) ? "Jump" : "Magnet"; /* what the input that does not phase works */
  draw_input_key(api, view.h, (ft_rect){x, y, two ? half : width, h}, br_ability_phases(ability) ? "Phase" : power,
                 w->held >> IN_ABILITY & 1);
  if (two) draw_input_key(api, view.h, (ft_rect){x + half + gap, y, half, h}, power, w->held >> IN_ABILITY2 & 1);
}

/* The run's time at the top of the view, by the game's clock, so it stops on the finish time the game shows.
 * The game has no running clock; this is how it writes a time over the track ("Best time: 6.383s" before a
 * race): white and bold with a thin black edge, in seconds. */
static void draw_timer(const ft_engine_api *api, const ft_world *w) {
  ft_rect view;
  if (!overlay_view(api, &view)) return;
  char text[32];
  const int32_t end = w->finish_tick >= 0 ? w->finish_tick : w->crash_tick;
  snprintf(text, sizeof(text), "%.3fs", (double)game_time_ticks(end >= 0 ? end : w->tick) / BR_TICKS_PER_SECOND);
  const float size = view.h * .06f;
  const ft_vec2 c = {view.x + view.w * .5f, view.y + view.h * .03f + size * .5f};
  draw_overlay_text(api, 20.3f, FONT_TIMER, c, size, (ft_color){1.f, 1.f, 1.f, 1.f}, text);
}

/* A small square where the bike (the middle of its wheels) was at the savestate, in the savestate's
 * green. Sized from the visible height, so it is the same on screen at any zoom. */
static br_vec bike_middle(const br_bike *b) {
  return (br_vec){(b->m[BR_FRONT].pos.x + b->m[BR_REAR].pos.x) * .5f, (b->m[BR_FRONT].pos.y + b->m[BR_REAR].pos.y) * .5f};
}

static void remember_bike(ft_game *game, int32_t world, int32_t tick, const ft_world *w) {
  if (!w || tick < 0) return;
  const uint32_t n = sizeof(game->recent) / sizeof(game->recent[0]);
  game->recent[(uint32_t)tick % n].world = world;
  game->recent[(uint32_t)tick % n].tick = tick;
  game->recent[(uint32_t)tick % n].pos = bike_middle(&w->bike);
}

static void draw_savestate_mark(ft_game *game, const ft_engine_api *api, const ft_render_frame *frame) {
  /* (the editor's own worlds only, not a faded prediction ghost) */
  if (frame->opacity >= 1.f && frame->world_index >= 0) {
    remember_bike(game, frame->world_index, frame->tick, frame->world);
    if (frame->previous_world && frame->previous_world != frame->world)
      remember_bike(game, frame->world_index, frame->tick - 1, frame->previous_world);
  }
  int32_t world_index = -1, tick = -1;
  if (!api->savestate || !api->savestate(&world_index, &tick) || frame->world_index != world_index) return;
  /* Taken again whenever its tick is drawn, so an edit before the savestate moves the square too. */
  if (frame->tick == tick && frame->opacity >= 1.f) game->savestate_mark_valid = false;
  if (!game->savestate_mark_valid || game->savestate_mark_world != world_index || game->savestate_mark_tick != tick) {
    const uint32_t n = sizeof(game->recent) / sizeof(game->recent[0]);
    const uint32_t slot = (uint32_t)(tick < 0 ? 0 : tick) % n;
    if (tick >= 0 && game->recent[slot].world == world_index && game->recent[slot].tick == tick) {
      game->savestate_mark_valid = true;
      game->savestate_mark_world = world_index;
      game->savestate_mark_tick = tick;
      game->savestate_mark_pos = game->recent[slot].pos;
    }
  }
  if (!game->savestate_mark_valid || game->savestate_mark_world != world_index || game->savestate_mark_tick != tick) return;
  if (!api->camera_get || !api->draw_polygon_smooth || !api->draw_polyline_smooth) return;
  ft_camera camera = {0};
  camera.struct_size = sizeof(camera);
  api->camera_get(&camera);
  if (camera.visible.h <= 0.f) return;
  const float h = camera.visible.h * .008f;
  const ft_vec2 c = to_view(frame->level, game->savestate_mark_pos);
  const ft_vec2 sq[4] = {{c.x - h, c.y - h}, {c.x + h, c.y - h}, {c.x + h, c.y + h}, {c.x - h, c.y + h}};
  api->draw_polygon_smooth(7.f, sq, 4, (ft_color){.35f, .85f, .45f, .9f});
  api->draw_polyline_smooth(7.1f, sq, 4, (ft_color){0.f, 0.f, 0.f, .6f}, camera.visible.h * .002f, true);
}

static void render(ft_game *game, const ft_render_frame *frame) {
  if (!game || !game->engine || !frame || !frame->level) return;
  const ft_engine_api *api = game->engine;
  const ft_level *L = frame->level;
  meshes_flush(api); /* the meshes a live edit replaced: the frame that drew them has been submitted */

  if (frame->pass == FT_PASS_LEVEL_BACKGROUND) {
    if (game->render_background_asset) draw_map_background(api, L);
    draw_track(game, api, L, game->render_track_asset, game->render_hitboxes);
    return;
  }
  if (frame->pass == FT_PASS_OVERLAY) {
    if (game->render_tilt_indicator && frame->world && frame->active) draw_tilt_indicator(api, frame->world->tilt_deg);
    if (game->render_inputs && frame->world && frame->active) draw_inputs(api, frame->world, game->render_tilt_indicator);
    if (game->render_timer && frame->world && frame->active) draw_timer(api, frame->world);
    return;
  }
  if (frame->pass != FT_PASS_ENTITIES || !frame->world) return;

  const ft_world *now = frame->world;
  const ft_world *before = frame->previous_world ? frame->previous_world : now;
  const float opacity = frame->opacity > 0.f ? frame->opacity : 1.f;
  br_vec pos[BR_MASS_COUNT];
  for (int i = 0; i < BR_MASS_COUNT; ++i) pos[i] = lerp(before->bike.m[i].pos, now->bike.m[i].pos, frame->alpha);
  /* the plane's wake follows one run per world, and another for it drawn faded (a prediction or a dimmed group) */
  const int wake_key = frame->world_index >= 0 ? frame->world_index * 2 + (opacity < 1.f) : -1;
  draw_bike(api, L, &now->bike, pos, opacity, game->render_game_assets, game->render_hitboxes, wake_key, (int)now->style - 1);
  draw_savestate_mark(game, api, frame);
}

/* ---- camera ------------------------------------------------------------------ */

static bool camera_update(ft_game *game, const ft_camera_frame *frame, ft_camera *inout) {
  if (!frame || !inout) return false;
  if (frame->mode != CAM_FOLLOW && !frame->recording) return false; /* recordings always follow */

  br_vec centre;
  float half;
  const ft_level *L;
  const ft_world *now = frame->world, *before = frame->previous_world;
  const ft_engine_api *api = game ? game->engine : NULL;
  const bool has_worlds = api && api->timeline_world_count && api->timeline_world_count() > 0;
  if (!now && has_worlds) {
    /* No player selected: follow the first world's bike at the editor's tick (which the Camera and
     * Render tabs drive), rather than leaving the view parked on the level's start. */
    ft_engine_state state;
    memset(&state, 0, sizeof(state));
    if (!api->get_state || !api->timeline_world_pair) return false;
    api->get_state(&state);
    if (!api->timeline_world_pair(0, state.current_tick, &before, &now) || !now) return false;
  }
  if (now) {
    if (!before) before = now;
    centre = lerp(before->cam, now->cam, frame->alpha);
    half = before->cam_half + (now->cam_half - before->cam_half) * frame->alpha;
    L = now->level;
  } else {
    /* A map that has just opened, before the timeline has any world: the game's starting framing. */
    if (has_worlds || !game || !game->current_level) return false;
    ft_world start;
    world_reset(&start, game->current_level);
    centre = start.cam;
    half = start.cam_half;
    L = game->current_level;
  }

  if (game && game->render_fixed_zoom) { /* one zoom throughout; the look-ahead (which scales with the zoom) to match */
    centre.x += BR_CAMERA_LEAD_SCALE * camera_lead_factor(L) * (BR_FIXED_HALF - half);
    half = BR_FIXED_HALF;
  }
  inout->position = to_view(L, centre);
  /* The game frames 2 * half of height whatever the screen shape. FrameTee keeps a fixed view area
   * (16 square units at zoom 1 here), so its height is 4 / sqrt(aspect) * zoom; solve for zoom. */
  const float aspect = inout->aspect > 0.f ? inout->aspect : 16.f / 9.f;
  inout->zoom = (2.f * half) * sqrtf(aspect) / 4.f;
  return true;
}

/* ---- HUD, events ------------------------------------------------------------- */

static uint32_t status_lines(ft_game *game, const ft_world *w, int32_t player, float alpha, char *out, uint32_t max_lines, uint32_t line_size) {
  (void)game;
  (void)alpha;
  if (!w || player != 0 || !out || max_lines == 0) return 0;
  uint32_t n = 0;
#define LINE(...)                                                                         \
  do {                                                                                    \
    if (n < max_lines) snprintf(out + (size_t)n++ * line_size, line_size, __VA_ARGS__); \
  } while (0)
  const br_mass *rider = &w->bike.m[w->bike.rider];
  char t[32];
  format_time(w->tick, t, sizeof(t));
  LINE("time %s  tick %d", t, w->tick);
  LINE("bike %s", br_bike_get(w->bike.bike_index)->name);
  LINE("rider %.4f, %.4f", rider->pos.x, rider->pos.y);
  LINE("speed %.3f", sqrtf(rider->vel.x * rider->vel.x + rider->vel.y * rider->vel.y));
  LINE("%s  rear %s  front %s", state_name(w->bike.state), w->bike.rear_touch ? "on" : "off", w->bike.front_touch ? "on" : "off");
  LINE("tilt %+.1f deg", w->tilt_deg);
  const uint8_t ability = br_bike_get(w->bike.bike_index)->ability;
  if (br_ability_uses_input2(ability))
    LINE("ability (%s) %s, ability 2 %s", br_ability_name(ability), w->bike.ability_on ? "ON" : "off", w->bike.ability2_on ? "ON" : "off");
  else if (br_ability_uses_input(ability)) LINE("ability (%s) %s", br_ability_name(ability), w->bike.ability_on ? "ON" : "off");
  else if (ability != BR_ABILITY_NONE) LINE("ability (%s)", br_ability_name(ability));
  if (w->finish_tick >= 0) {
    format_time(game_time_ticks(w->finish_tick), t, sizeof(t));
    LINE("finished %s (tick %d)", t, w->finish_tick);
  } else if (w->crash_tick >= 0) {
    format_time(game_time_ticks(w->crash_tick), t, sizeof(t));
    LINE("crashed at %s (tick %d)", t, w->crash_tick);
  }
#undef LINE
  return n;
}

static bool player_label(ft_game *game, const ft_world *w, int32_t player, char *out, size_t out_size) {
  (void)game;
  if (!w || player != 0 || !out) return false;
  if (w->finish_tick >= 0) {
    format_time(game_time_ticks(w->finish_tick), out, out_size);
    return true;
  }
  if (w->crash_tick >= 0) {
    snprintf(out, out_size, "crashed");
    return true;
  }
  return false;
}

static void emit_event(void (*emit)(void *, const ft_timeline_event *), void *user, int32_t tick, const char *category, const char *text,
                       ft_color color) {
  ft_timeline_event e = {0};
  e.struct_size = sizeof(e);
  e.tick = tick;
  e.player = 0;
  e.category = category;
  e.text = text;
  e.color = color;
  emit(user, &e);
}

static void collect_events(ft_game *game, const ft_world *prev, const ft_world *w, void (*emit)(void *user, const ft_timeline_event *event),
                           void *user) {
  (void)game;
  if (!prev || !w || !emit) return;
  if (w->crash_tick >= 0 && prev->crash_tick < 0) emit_event(emit, user, w->tick, "crash", "Crash", (ft_color){1.f, 0.35f, 0.3f, 1.f});
  if (w->finish_tick >= 0 && prev->finish_tick < 0) emit_event(emit, user, w->tick, "finish", "Finish", (ft_color){0.35f, 1.f, 0.5f, 1.f});
}

/* ---- export: TAS playback file for the game itself --------------------------- */

/* A .brtas file replays a run in the real game through the playback mod (see README):
 *   brtas 1
 *   level <id>
 *   ticks <n>
 *   <throttle> <brake> <tilt bits>     one line per tick from tick 0, tilt as raw float bits in hex */
static const ft_exporter_desc kExporters[] = {
    {"brtas", "Bike Race TAS playback", "brtas", "Bike Race TAS playback"},
};

static uint32_t exporter_count(ft_game *game) {
  (void)game;
  return 1;
}

static const ft_exporter_desc *exporter_desc(ft_game *game, uint32_t index) {
  (void)game;
  return index == 0 ? &kExporters[0] : NULL;
}

/* The timeline world a track rides in, and that world's start offset (global ticks). */
static bool track_world(ft_game *game, int32_t track, uint32_t *out_world, int32_t *out_start) {
  const ft_engine_api *api = game->engine;
  if (!api->timeline_world_count || !api->timeline_world_info || !api->timeline_player_track) return false;
  for (uint32_t wi = 0; wi < api->timeline_world_count(); ++wi) {
    ft_timeline_world_info info = {.struct_size = sizeof(info)};
    if (!api->timeline_world_info(wi, &info)) continue;
    for (uint32_t p = 0; p < info.player_count; ++p) {
      if (api->timeline_player_track(wi, p) != track) continue;
      *out_world = wi;
      *out_start = info.start_offset;
      return true;
    }
  }
  return false;
}

/* A track's world at its first tick, NULL if unknown. */
static const ft_world *track_start_world(ft_game *game, int32_t track) {
  const ft_engine_api *api = game->engine;
  uint32_t wi = 0;
  int32_t start = 0;
  const ft_world *previous = NULL, *current = NULL;
  if (!api->timeline_world_pair || !track_world(game, track, &wi, &start)) return NULL;
  return api->timeline_world_pair(wi, start, &previous, &current) && current ? current : previous;
}

/* The bike a track starts on (0, the regular bike, if unknown). */
static int32_t track_bike(ft_game *game, int32_t track) {
  const ft_world *w = track_start_world(game, track);
  return w ? w->bike.bike_index : 0;
}

/* The look it was given: 1 + its place in kBikeStyles, 0 for the bike's own. */
static int track_style(ft_game *game, int32_t track) {
  const ft_world *w = track_start_world(game, track);
  return w ? w->style : 0;
}

static bool write_brtas(ft_game *game, const char *path, int32_t track, int32_t last) {
  if (!game || !path || last < 0 || !game->engine->get_player_input) return false;
  FILE *f = fopen(path, "w");
  if (!f) return false;
  fprintf(f, "brtas 1\nlevel %s\nticks %d\n", game->current_level ? game->current_level->id : "unknown", last + 1);
  /* Says which bike to pick in the game; the playback mod skips it (a line of two words). */
  fprintf(f, "bike %s\n", br_bike_get(track_bike(game, track))->id);
  for (int32_t tick = 0; tick <= last; ++tick) {
    br_input_record rec = {0};
    if (!game->engine->get_player_input(track, tick, &rec)) memset(&rec, 0, sizeof(rec));
    uint32_t bits;
    memcpy(&bits, &rec.tilt_deg, sizeof(bits));
    fprintf(f, "%d %d %08x\n", rec.throttle ? 1 : 0, rec.brake ? 1 : 0, bits);
  }
  return fclose(f) == 0;
}

/* Last tick the engine holds input for on a track (it answers false past the end), and the
 * track's length in ticks when `out_length` is given. */
static int32_t track_inputs(ft_game *game, int32_t track, int32_t *out_length) {
  br_input_record rec;
  int32_t last = -1, tick = 0;
  for (; tick < 60 * 60 * 60; ++tick) { /* an hour of ticks at most */
    if (!game->engine->get_player_input(track, tick, &rec)) break;
    /* The timeline reports every tick of its length, so only ticks with an input count. */
    if (rec.throttle || rec.brake || rec.tilt_deg != 0.f) last = tick;
  }
  if (out_length) *out_length = tick;
  return last;
}

/* How long a run may coast on after its track ends and still count as finishing: in the game the
 * bike rolls on once the inputs stop. */
#define BR_COAST_TICKS (10 * BR_TICKS_PER_SECOND)

/* The tick a track's run finishes on, or -1: anywhere on the track, or while it coasts on for
 * BR_COAST_TICKS after it. */
static int32_t track_finish_tick(ft_game *game, int32_t track) {
  const ft_engine_api *api = game->engine;
  uint32_t wi = 0;
  int32_t start = 0, length = 0;
  if (!api->get_player_input || !api->timeline_world_pair || !track_world(game, track, &wi, &start)) return -1;
  track_inputs(game, track, &length);
  const ft_world *previous = NULL, *current = NULL;
  /* the finish, once crossed, stays in the world: one look at the end covers the whole run */
  if (!api->timeline_world_pair(wi, start + length + BR_COAST_TICKS, &previous, &current) || !current) return -1;
  return current->finish_tick;
}

static bool export_run(ft_game *game, uint32_t index, const ft_export_request *request) {
  if (!game || index != 0 || !request || !request->path) return false;
  const int32_t track = request->players && request->player_count > 0 ? request->players[0] : 0;
  const bool ok = write_brtas(game, request->path, track, request->end_tick);
  if (request->progress) request->progress(request->progress_user, 1.f, ok ? "Done" : "Write failed");
  return ok;
}

#define BR_PANEL_PLAYER "Bike Race Player"

static void add_trait(char *out, size_t size, const char *trait) {
  const size_t used = strlen(out);
  if (used < size) snprintf(out + used, size - used, "%s%s", used ? ", " : "", trait);
}

/* The selected track's bike: the engine's starting-state editor (where the bike is set), with the
 * bike numbers and what each one changes. */
/* Which list the panel's bike picker shows: the game's own bikes by their game bike type, or the bikes
 * added from other APKs, numbered from 1. */
static int g_bike_list_modded;

static void bike_traits(const br_bike_params *b, char *traits, size_t size) {
  traits[0] = 0;
  char lean[24];
  snprintf(lean, sizeof(lean), "lean x%.1f", b->lean_gain);
  if (b->lean_gain != 1.0f) add_trait(traits, size, lean);
  if (b->front_x != 0.17f) add_trait(traits, size, "long wheelbase");
  if (b->unbreakable) add_trait(traits, size, "never crashes");
  if (b->body_collides) add_trait(traits, size, "rider touches ground");
  if (b->reverse) add_trait(traits, size, "brake drives backwards");
  if (b->all_wheel) add_trait(traits, size, "all-wheel drive");
  if (b->extra_chances > 0) add_trait(traits, size, "extra chance (not simulated)");
  if (b->ability == BR_ABILITY_PHASE) add_trait(traits, size, "ability: phase (W toggles: passes through lines)");
  if (b->ability == BR_ABILITY_MAGNET) add_trait(traits, size, "ability: magnet (W toggles: lines pull the wheels in)");
  if (b->ability == BR_ABILITY_MONSTER) add_trait(traits, size, "monster: big wheels, soft suspension; W toggles extend (jump)");
  if (b->ability == BR_ABILITY_PLANE) add_trait(traits, size, "plane: wings lift in the air, brake folds them");
  if (b->ability == BR_ABILITY_PHASE_MONSTER_PLANE)
    add_trait(traits, size, "phase monster plane: monster wheels and wings; W phases, S jumps (Ability 2)");
  if (b->ability == BR_ABILITY_PHASE_MAGNET_PLANE)
    add_trait(traits, size, "phase magnet plane: plane frame and wings; W phases, S magnet (Ability 2)");
  if (b->tuned) add_trait(traits, size, "custom physics constants");
  char pace[32];
  snprintf(pace, sizeof(pace), "time x%.2f", b->time_scale);
  if (b->time_scale > 0.f) add_trait(traits, size, pace);
}

/* ---- custom bikes: the Create bike editor ---------------------------------------------------------
 * Bikes made here are for testing only: Regular's art, every stat the simulation reads open to change.
 * They live in the project (project_save). A track rides one by its code (2000 + slot). */

/* Calls fn for every track, with the bike it starts on. */
static void for_each_track(ft_game *game, void (*fn)(ft_game *game, int32_t track, int32_t bike, void *user), void *user) {
  const ft_engine_api *api = game->engine;
  if (!api->timeline_world_count || !api->timeline_world_info || !api->timeline_player_track) return;
  for (uint32_t wi = 0; wi < api->timeline_world_count(); ++wi) {
    ft_timeline_world_info info = {.struct_size = sizeof(info)};
    if (!api->timeline_world_info(wi, &info)) continue;
    for (uint32_t p = 0; p < info.player_count; ++p) {
      const int32_t track = api->timeline_player_track(wi, p);
      if (track >= 0) fn(game, track, track_bike(game, track), user);
    }
  }
}

/* Puts every track riding `index` back at the start with the bike as it is now (its wheelbase or wheel
 * size may have changed), which also simulates them again. */
static void respawn_one(ft_game *game, int32_t track, int32_t bike, void *user) {
  if (bike == *(const int32_t *)user && game->engine->set_starting_int)
    game->engine->set_starting_int(track, "bike", bike_code(bike));
}

static void bike_changed(ft_game *game, int32_t index, bool respawn) {
  br_bike_params *b = br_custom_get(index - BR_CUSTOM_INDEX);
  if (b) {
    br_bike_tuning def;
    br_bike_tuning_default(&def);
    b->tuned = memcmp(&b->tune, &def, sizeof(def)) != 0; /* untouched constants ride exactly as the game's */
  }
  if (respawn) for_each_track(game, respawn_one, &index);
  else if (game->engine->invalidate_simulation) game->engine->invalidate_simulation(0);
  if (game->engine->mark_dirty) game->engine->mark_dirty();
}

/* The Regular bike's stats: the start of every new custom bike. */
static br_bike_params regular_stats(void) {
  const int32_t regular = br_bikes_imported() ? bike_vanilla_index(0) : 0;
  br_bike_params b = *br_bike_get(regular >= 0 ? regular : 0);
  b.ability = BR_ABILITY_NONE;
  b.extra_chances = 0;
  b.game_type = -1;
  b.tuned = false;
  br_bike_tuning_default(&b.tune);
  return b;
}

typedef struct removed_track {
  int32_t track, bike;
} removed_track;
typedef struct removed_list {
  removed_track *t;
  int n, cap;
} removed_list;

static void collect_track(ft_game *game, int32_t track, int32_t bike, void *user) {
  (void)game;
  removed_list *l = (removed_list *)user;
  if (l->n == l->cap) {
    const int cap = l->cap ? l->cap * 2 : 64;
    removed_track *grown = (removed_track *)realloc(l->t, sizeof(*grown) * (size_t)cap);
    if (!grown) return;
    l->t = grown;
    l->cap = cap;
  }
  l->t[l->n++] = (removed_track){track, bike};
}

/* Deletes custom slot k: its tracks go back to Regular, the tracks on later slots keep their bike. */
static void custom_delete(ft_game *game, int32_t k) {
  removed_list l = {0};
  for_each_track(game, collect_track, &l);
  br_custom_remove(k);
  const int32_t regular = br_bikes_imported() ? bike_vanilla_index(0) : 0;
  for (int i = 0; i < l.n; ++i) {
    const int32_t slot = l.t[i].bike - BR_CUSTOM_INDEX;
    if (l.t[i].bike < BR_CUSTOM_INDEX || slot < k || !game->engine->set_starting_int) continue;
    const int32_t now = slot == k ? (regular >= 0 ? regular : 0) : l.t[i].bike - 1;
    game->engine->set_starting_int(l.t[i].track, "bike", bike_code(now));
  }
  free(l.t);
}

/* One float stat: changes ride at once; letting go puts the bike back at the start when `respawn`. */
static void stat_float(ft_game *game, int32_t index, const char *label, float *v, float speed, float lo, float hi,
                       const char *format, bool respawn, const char *tip) {
  igSetNextItemWidth(140.f);
  if (igDragFloat(label, v, speed, lo, hi, format, 0)) bike_changed(game, index, false);
  if (igIsItemDeactivatedAfterEdit()) bike_changed(game, index, respawn);
  if (tip && igIsItemHovered(0)) igSetTooltip("%s", tip);
}

static void stat_bool(ft_game *game, int32_t index, const char *label, bool *v, const char *tip) {
  if (igCheckbox(label, v)) bike_changed(game, index, false);
  if (tip && igIsItemHovered(0)) igSetTooltip("%s", tip);
}

static void custom_bike_editor(ft_game *game, int32_t player, int32_t current) {
  if (igButton("Create bike", (ImVec2){0.f, 0.f})) {
    char name[48];
    snprintf(name, sizeof(name), "Custom bike %d", br_custom_count());
    const br_bike_params b = regular_stats();
    const int32_t k = br_custom_add(&b, name);
    if (k >= BR_CUSTOM_FIXED && game->engine->set_starting_int) game->engine->set_starting_int(player, "bike", BR_BIKE_CUSTOM_BASE + k);
  }
  if (igIsItemHovered(0)) igSetTooltip("A new test bike with Regular's stats and art; this track starts on it. Change its stats below.");
  if (!bike_is_custom(current)) return;
  const int32_t k = current - BR_CUSTOM_INDEX;
  br_bike_params *b = br_custom_get(k);
  if (k < BR_CUSTOM_FIXED) {
    static const char *const about[BR_CUSTOM_FIXED] = {
        "From Bike Race Deluxe (fixed). W toggles its ability (phase); while it is 1 the bike passes through every line. The Ghost bike's stats with lean 1.5, so it never crashes.",
        "From Bike Race Offline (fixed). W toggles the magnet; while it is 1, any line within 0.72 pulls each wheel towards it (strongest within 0.1). All-wheel drive, Regular's stats.",
        "From Bike Race Offline (fixed). 0.15 wheels on a long frame with soft rider springs; W toggles extend: the suspension pushes out 0.22, with a kick when a wheel is down. Lean 1.5 (steers harder in the air), climbs steep slopes harder, all-wheel drive. Crashes only when the rider point touches a line.",
        "From Bike Race Offline (fixed). Small wheels; in the air the wings give lift from the wheelbase's angle and the tilt, rolling fast on the rear wheel lifts it off. Brake folds the wings. Top speed 132; crashes at the helmet. It has no W ability.",
        "An experiment (fixed): the three in one. The Monster's frame, 0.15 wheels and suspension, the Plane's wings (brake folds them) and top speed 132. Two abilities: W phases (Ability: passes through every line, cannot crash), S jumps (Ability 2: the suspension extends). Crashes as the Monster does.",
        "An experiment (fixed): the Plane's frame, small wheels, wings (brake folds them) and top speed 132, all-wheel drive. Two abilities: W phases (Ability: passes through every line, cannot crash), S switches the magnet (Ability 2: lines within 0.72 pull the wheels in, even while phasing). Crashes at the helmet, as the Plane does.",
    };
    igTextWrapped("%s", about[k]);
    return;
  }
  igPushID_Int(k);
  igSeparatorText("Edit bike");
  static char name_buf[96];
  static int32_t name_for = -1;
  if (name_for != current) {
    snprintf(name_buf, sizeof(name_buf), "%s", b->name);
    name_for = current;
  }
  igSetNextItemWidth(220.f);
  if (igInputText("Name", name_buf, sizeof(name_buf), 0, NULL, NULL)) {
    br_custom_set_name(k, name_buf);
    if (game->engine->mark_dirty) game->engine->mark_dirty();
  }
  igTextDisabled("Art: Regular (fixed). Changes ride at once.");

  igSeparatorText("Drive");
  stat_float(game, current, "Top speed", &b->top_speed, 0.5f, 0.f, 10000.f, "%.3f", false, "Speed cap for driving (Regular 44, Super 132)");
  stat_float(game, current, "Power", &b->power, 0.1f, 0.f, 10000.f, "%.3f", false, "Throttle acceleration (Regular 16)");
  stat_float(game, current, "Brake", &b->brake, 0.1f, 0.f, 10000.f, "%.3f", false, "Brake strength (Regular 12)");
  stat_float(game, current, "Lean", &b->lean_gain, 0.05f, 0.f, 100.f, "%.3f", false, "How hard tilt turns the bike (Regular 1, Acrobatic 1.5)");
  stat_float(game, current, "Gravity X", &b->gravity.x, 0.05f, -1000.f, 1000.f, "%.3f", false, NULL);
  stat_float(game, current, "Gravity Y", &b->gravity.y, 0.05f, -1000.f, 1000.f, "%.3f", false, "Downwards is negative (Regular -4, Super -6)");
  stat_float(game, current, "Substep multiplier", &b->level_mult, 0.05f, 0.05f, 50.f, "%.3f", false,
             "Upgrade level: more physics substeps per frame (1 = level 0)");
  stat_float(game, current, "Wheel spin", &b->wheel_torque, 50.f, 0.f, 100000.f, "%.0f", false, "Visual wheel spin only");

  igSeparatorText("Frame");
  stat_float(game, current, "Front wheel X", &b->front_x, 0.005f, -5.f, 5.f, "%.4f", true, "Front axle from the rider (Regular 0.17, long 0.25)");
  stat_float(game, current, "Rear wheel X", &b->rear_x, 0.005f, -5.f, 5.f, "%.4f", true, "Rear axle from the rider (Regular -0.2, long -0.285)");

  igSeparatorText("Abilities");
  stat_bool(game, current, "Never crashes", &b->unbreakable, "Unbreakable: the rider touching a line is not a crash");
  stat_bool(game, current, "Rider touches ground", &b->body_collides, "The rider point collides with lines like a wheel");
  stat_bool(game, current, "Brake drives backwards", &b->reverse, "Santa bikes: brake reverses");
  stat_bool(game, current, "All-wheel drive", &b->all_wheel, "The front wheel drives while the rear is in the air");
  {
    static const char *const names[BR_ABILITY_COUNT] = {"None", "Phase", "Magnet", "Monster", "Plane", "Phase Monster Plane",
                                                        "Phase Magnet Plane"};
    int ability = b->ability < BR_ABILITY_COUNT ? b->ability : 0;
    igSetNextItemWidth(140.f);
    if (igCombo_Str_arr("Ability", &ability, names, BR_ABILITY_COUNT, -1)) {
      b->ability = (uint8_t)ability;
      bike_changed(game, current, true); /* monster and plane bring their own wheels and frame */
    }
    if (igIsItemHovered(0))
      igSetTooltip("Phase, Magnet, Monster: W toggles it. Monster and Plane also bring the offline mod's wheels and frame (their wheel radius and rider height replace the constants below).");
  }

  if (igTreeNode_Str("Physics constants (same for every game bike)")) {
    br_bike_tuning *t = &b->tune;
    stat_float(game, current, "Rider mass", &t->rider_mass, 0.01f, 0.01f, 1000.f, "%.3f", true, "Game: 1");
    stat_float(game, current, "Front wheel mass", &t->front_mass, 0.01f, 0.01f, 1000.f, "%.3f", true, "Game: 1");
    stat_float(game, current, "Rear wheel mass", &t->rear_mass, 0.01f, 0.01f, 1000.f, "%.3f", true, "Game: 1");
    stat_float(game, current, "Frame stiffness", &t->frame_stiffness, 10.f, 0.f, 1000000.f, "%.1f", false, "Rider-wheel and wheelbase springs. Game: 1600");
    stat_float(game, current, "Frame damping", &t->frame_damping, 0.5f, 0.f, 100000.f, "%.2f", false, "Game: 40");
    stat_float(game, current, "Ground stiffness", &t->ground_stiffness, 10.f, 0.f, 1000000.f, "%.1f", false, "Wheel-ground spring. Game: 4900");
    stat_float(game, current, "Ground damping", &t->ground_damping, 0.5f, 0.f, 100000.f, "%.2f", false, "Game: 112");
    stat_float(game, current, "Wheel radius", &t->wheel_radius, 0.002f, 0.001f, 5.f, "%.4f", true, "Contact distance. Game: 0.1");
    stat_float(game, current, "Rider height", &t->rider_height, 0.002f, -5.f, 5.f, "%.4f", true, "Rider point above the axles. Game: 0.32");
    stat_float(game, current, "Crash radius", &t->crash_radius, 0.002f, 0.f, 5.f, "%.4f", false, "Rider point vs lines. Game: 0.05");
    stat_float(game, current, "Rider test margin", &t->head_margin, 0.005f, 0.f, 10.f, "%.3f", false,
               "How near a line the rider is tested at all. Game: 0.38");
    stat_float(game, current, "Wheel test margin", &t->wheel_margin, 0.005f, 0.f, 10.f, "%.3f", false,
               "How near a line a wheel is tested at all. Game: 0.2");
    if (igSmallButton("Game values")) {
      br_bike_tuning_default(t);
      bike_changed(game, current, true);
    }
    igTreePop();
  }
  igSpacing();
  if (igButton("Reset to Regular", (ImVec2){0.f, 0.f})) {
    const char *id = b->id, *name = b->name; /* the slot's own strings */
    *b = regular_stats();
    b->id = id;
    b->name = name;
    bike_changed(game, current, true);
  }
  igSameLine(0.f, 8.f);
  if (igButton("Delete bike", (ImVec2){0.f, 0.f})) {
    custom_delete(game, k);
    name_for = -1;
  }
  if (igIsItemHovered(0)) igSetTooltip("Tracks on this bike go back to Regular.");
  igPopID();
}

/* The ability input's lane: shown only while the selected track rides a bike with an ability. */
static void ability_lane_update(ft_game *game, const ft_ui_frame *frame) {
  const int32_t player = frame->state.selected_player;
  const uint8_t ability = player >= 0 && game->current_level ? br_bike_get(track_bike(game, player))->ability : BR_ABILITY_NONE;
  if (br_ability_uses_input(ability)) kInputFields[IN_ABILITY].flags &= ~(uint32_t)FT_INPUT_FLAG_EDITOR_HIDDEN;
  else kInputFields[IN_ABILITY].flags |= FT_INPUT_FLAG_EDITOR_HIDDEN;
  /* and the second ability's, for a bike with two */
  if (br_ability_uses_input2(ability)) kInputFields[IN_ABILITY2].flags &= ~(uint32_t)FT_INPUT_FLAG_EDITOR_HIDDEN;
  else kInputFields[IN_ABILITY2].flags |= FT_INPUT_FLAG_EDITOR_HIDDEN;
}

/* The game's own name for each bike type: the constant names of its bike enum (Ca/c in 8.33.0), whose
 * ordinal is the type number. */
static const char *const kGameTypeNames[] = {
    "REGULAR", "SUPER", "KIDS", "GHOST", "NINJA", "COP", "RETRO", "BRONZE", "SILVER", "GOLD", "GIRL", "ACROBATIC", "BEAT",
    "SPAM", "ULTRA", "ZOMBIE", "ARMY", "HALLOWEEN", "THANKSGIVING", "SANTA", "EASTER",
    "NOT_USED_IOS_DAILY_WORLD_BIKE_INDEX_HOLDER", "WORLDCUP_USA", "WORLDCUP_ENGLAND", "WORLDCUP_AUSTRALIA",
    "WORLDCUP_NETHERLANDS", "WORLDCUP_FRANCE", "WORLDCUP_GERMANY", "WORLDCUP_BRAZIL", "WORLDCUP_SPAIN", "WORLDCUP_JAPAN",
    "WORLDCUP_BELGIUM", "WORLDCUP_MEXICO", "WORLDCUP_ITALY", "WORLDCUP_ARGENTINA", "FEST_COMMON1", "FEST_PRE_REVERSE",
    "FEST_PRE_UNBREAKABLE", "FEST_PRE_ACROBATIC", "FEST_PRE_HOG", "FEST_PRE_ALLWHEEL", "FEST_PRE_GHOST",
    "FEST_PRE_EXTRACHANCE", "FEST_PRE_TURBO", "FEST_COMMON2", "FEST_REVERSE", "FEST_UNBREAKABLE", "FEST_ACROBATIC",
    "FEST_HOG", "FEST_ALLWHEEL", "FEST_GHOST", "FEST_EXTRACHANCE", "FEST_TURBO", "FEST_COMMON3", "FEST_ACROBATIC_TURBO",
    "FEST_REVERSE_GHOST", "FEST_UNBREAKABLE_ACROBATIC", "FEST_REVERSE_UNBREAKABLE", "FEST_ACROBATIC_HOG",
    "FEST_ALLWHEEL_TURBO", "FEST_HOG_ALLWHEEL", "FEST_HOG_EXTRACHANCE", "FEST_COMMON4", "FEST_REVERSE_GHOST_TURBO",
    "FEST_REVERSE_ACROBATIC_GHOST", "FEST_REVERSE_UNBREAKABLE_ACROBATIC", "FEST_UNBREAKABLE_ACROBATIC_HOG",
    "FEST_HOG_ALLWHEEL_TURBO", "FEST_HOG_ALLWHEEL_EXTRA_CHANCE", "FEST_REVERSE_ACROBATIC_GHOST_TURBO",
    "FEST_REVERSE_UNBREAKABLE_ACROBATIC_HOG", "FEST_HOG_ALLWHEEL_EXTRACHANCE_TURBO", "SUPER_BOWL", "JULY_FOURTH",
    "SANTA_HOG", "DUEL_BLUE", "DUEL_RED", "VALENTINES", "RAINBOW", "MOON", "NOT_USED_IOS_DUEL_NORMAL",
    "NOT_USED_IOS_DUEL_GHOST", "NOT_USED_IOS_DUEL_NITRO", "NOT_USED_IOS_DUEL_SPEED", "NOT_USED_IOS_DUEL_ACCELERATION",
    "NOT_USED_IOS_DUEL_ACROBATIC", "NOT_USED_IOS_DUEL_NORMAL2", "NOT_USED_IOS_DUEL_GHOST_ACROBATIC",
    "NOT_USED_IOS_DUEL_NITRO_ACCELERATION", "NOT_USED_IOS_DUEL_SPEED_ACCELERATION", "BLACK_FRIDAY", "DOORBUSTER",
    "BLACK_THUNDER",
};
#define BR_GAME_TYPE_COUNT ((int32_t)(sizeof(kGameTypeNames) / sizeof(kGameTypeNames[0])))

static const char *game_type_name(int32_t type) {
  return type >= 0 && type < BR_GAME_TYPE_COUNT ? kGameTypeNames[type] : "";
}

/* Names for the game types with no bike on Android, shown greyed in the picker: 80-89 are the iOS 8.3.1
 * Duels build's bikes, 21 is the save key "Bike_DailyBonus" (decoded from Ca/J; never named in the game). */
static const struct {
  int32_t type;
  const char *name;
} kUnusedTypes[] = {
    {21, "Daily Bonus Bike"}, {80, "Rookie"},   {81, "Deathrow"}, {82, "Turbo"},      {83, "Rocket"},   {84, "Lightning"},
    {85, "Stunt"},            {86, "Vintage"},  {87, "Dead Rider"}, {88, "Dragster"}, {89, "Mirage"},
};

/* The other version of a bike that has an iOS and an iODroid one (Rainbow and Moon), or -1. */
static int32_t bike_other_version(int32_t index) {
  if (index < 0 || index >= BR_CUSTOM_INDEX || bike_is_modded(index)) return -1;
  const int32_t type = br_bike_get(index)->game_type;
  if (type < 0) return -1;
  return bike_vanilla_index(type >= BR_IOS_TYPE ? type - BR_IOS_TYPE : BR_IOS_TYPE + type);
}

/* Which version the picker's row shows, by game type: the one the track rides, or the one last swapped to. */
static bool g_show_ios[BR_IOS_TYPE];

static int32_t bike_shown_version(int32_t index, int32_t current) {
  const int32_t ios = bike_other_version(index);
  if (ios < 0) return index;
  bool *show = &g_show_ios[br_bike_get(index)->game_type];
  if (current == index || current == ios) *show = current == ios;
  return *show ? ios : index;
}

/* One row of the picker: `index` is the bike (-1 for an unused game type `type`, shown greyed). Clicking
 * a bike makes it the track's starting bike; hovering shows its stats. */
static void bike_picker_row(ft_game *game, int32_t player, int32_t current, const char *number, int32_t index, int32_t type) {
  igTableNextRow(0, 0);
  igTableNextColumn();
  if (index < 0) {
    const char *name = "(unused)";
    for (size_t i = 0; i < sizeof(kUnusedTypes) / sizeof(kUnusedTypes[0]); ++i)
      if (kUnusedTypes[i].type == type) name = kUnusedTypes[i].name;
    igTextDisabled("%s", number);
    igTableNextColumn();
    igTextDisabled("%s", name);
    if (igIsItemHovered(0)) igSetTooltip("ID: %s", game_type_name(type));
    return;
  }
  const br_bike_params *b = br_bike_get(index);
  char label[48];
  snprintf(label, sizeof(label), "%s##bike%d", number, index);
  /* A selectable grows by half the item spacing above and below; in a table that only fills the row
   * when the spacing is exactly the cell padding, so with the editor's larger spacing the highlight
   * reached into the row above. With the spacing set to it, the highlight is the row. */
  const ImGuiStyle *style = igGetStyle();
  igPushStyleVar_Vec2(ImGuiStyleVar_ItemSpacing, (ImVec2){style->ItemSpacing.x, style->CellPadding.y * 2.f});
  const bool clicked = igSelectable_Bool(label, index == current, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, (ImVec2){0.f, 0.f});
  igPopStyleVar(1);
  if (clicked && index != current && game->engine->set_starting_int) game->engine->set_starting_int(player, "bike", bike_code(index));
  if (igIsItemHovered(0)) {
    char traits[192];
    bike_traits(b, traits, sizeof(traits));
    /* the game's ID name; built-in and custom bikes have none */
    const char *id = index >= BR_CUSTOM_INDEX ? "" : game_type_name(b->game_type);
    igSetTooltip("%s%s%sTop speed: %.1f\nPower: %.1f\nBrake: %.1f\nGravity: %.2f%s%s", id[0] ? "ID: " : "", id,
                 id[0] ? "\n" : "", b->top_speed, b->power, b->brake, -b->gravity.y, traits[0] ? "\n" : "", traits);
  }
  igTableNextColumn();
  igText("%s", b->name);
  const int32_t other = bike_other_version(index);
  if (other < 0) return;
  igSameLine(0.f, 8.f);
  igPushID_Int(type);
  if (igSmallButton("Swap")) {
    g_show_ios[type] = br_bike_get(other)->game_type >= BR_IOS_TYPE;
    if (index == current && game->engine->set_starting_int) game->engine->set_starting_int(player, "bike", bike_code(other));
  }
  if (igIsItemHovered(0)) igSetTooltip("%s", br_bike_get(other)->name);
  igPopID();
}

/* Part of a texture (uv: left, top, right, bottom) in a panel, `w` by `h` points about `centre`. */
static void panel_image(const ft_engine_api *engine, ImDrawList *dl, ft_texture *texture, const float uv[4], ImVec2 centre, float w, float h) {
  const uint64_t id = panel_texture(engine, texture);
  if (!id) return;
  const ImTextureRef_c ref = {._TexData = NULL, ._TexID = (ImTextureID)id};
  ImDrawList_AddImage(dl, ref, (ImVec2_c){centre.x - w * .5f, centre.y - h * .5f}, (ImVec2_c){centre.x + w * .5f, centre.y + h * .5f},
                      (ImVec2_c){uv[0], uv[1]}, (ImVec2_c){uv[2], uv[3]}, 0xFFFFFFFFu);
}

/* A bike at rest in one of its styles (a place in kBikeStyles, -1 for its own look), as draw_bike_sprite
 * places it. `ground` is the point between its wheels, `unit` the points to one unit of the game. */
static void draw_style_picture(ft_game *game, ImDrawList *dl, int32_t bike, int index, ImVec2 ground, float unit) {
  const ft_engine_api *api = game->engine;
  const br_bike_params *p = br_bike_get(bike);
  const br_bike_visual *visual = bike_visual(bike);
  const float middle = (p->front_x + p->rear_x) * .5f;

  const int slot = bike_wheel_slot(bike), drawing = slot == 0 ? visual->wheel_style : 0;
  const float whole[4] = {0.f, 0.f, 1.f, 1.f}, *uv = whole;
  ft_texture *wheel = NULL;
  float shape = 1.f; /* height / width */
  if (slot == 0 && drawing >= 0 && drawing < 3) {
    const int atlas = map_atlas_for_world(game->current_level->world > 0 ? game->current_level->world : 1);
    if (atlas >= 0) map_atlas_load(api, atlas);
    if (atlas >= 0) wheel = g_map_atlases[atlas].texture;
    uv = kWheelCrop[drawing];
    shape = (uv[3] - uv[1]) / (uv[2] - uv[0]);
  }
  if (!wheel) {
    wheel_sprite_load(api, slot);
    wheel = g_wheel_sprites[slot].texture;
    if (slot != 0 && g_wheel_sprites[slot].width) shape = (float)g_wheel_sprites[slot].height / (float)g_wheel_sprites[slot].width;
  }
  const float wheels[2] = {p->front_x, p->rear_x};
  for (int i = 0; wheel && i < 2; ++i)
    panel_image(api, dl, wheel, uv, (ImVec2){ground.x + (wheels[i] - middle) * unit, ground.y - .1f * unit}, .2f * unit, .2f * shape * unit);

  const br_bike_sprite *own = bike < (int32_t)(sizeof(g_bike_sprites) / sizeof(g_bike_sprites[0])) ? &g_bike_sprites[bike] : NULL;
  ImVec2 body = {ground.x + (visual->offset_x - middle) * unit, ground.y - (.31f + visual->offset_y) * unit};
  const br_bike_sprite *styled = style_sprite(api, index);
  if (styled && visual->crop_w > 0.f) {
    const br_bike_style *st = &kBikeStyles[index];
    const float pixel = visual->scale / (visual->crop_w * 256.f) * unit, size = (float)styled->art_size;
    const float crop[4] = {0.f, 0.f, st->crop_w / size, st->crop_h / size};
    body.x += st->shift_x * pixel;
    body.y += st->shift_y * pixel;
    panel_image(api, dl, styled->texture, crop, body, st->crop_w * pixel, st->crop_h * pixel);
  } else if (own) {
    bike_sprite_load(api, bike);
    if (own->state != 1 || visual->crop_w <= 0.f) return;
    const float crop[4] = {0.f, 0.f, visual->crop_w, visual->crop_h};
    panel_image(api, dl, own->texture, crop, body, visual->scale * unit, visual->scale * visual->crop_h / visual->crop_w * unit);
  }
}

/* The Style button, next to the bike's name: it shows the styles the game has for this bike, and a click on
 * one takes it. Nothing for a bike with none, or when the imported APK had no art for them. */
static void bike_style_button(ft_game *game, int32_t player, int32_t current) {
  if (current < 0 || current >= BR_CUSTOM_INDEX || !br_bikes_imported() || bike_is_modded(current)) return;
  const int32_t type = br_bike_get(current)->game_type;
  if (!style_has_art(game->engine, bike_style_find(type, 1)) && !style_has_art(game->engine, bike_style_find(type, 2))) return;
  const int picked = track_style(game, player) - 1;
  const int shown = picked >= 0 && picked < BR_STYLE_COUNT && kBikeStyles[picked].type == type ? kBikeStyles[picked].style : 0;
  igSameLine(0.f, 12.f);
  if (igSmallButton("Style")) igOpenPopup_Str("bike_styles", 0);
  if (!igBeginPopup("bike_styles", 0)) return;
  const float unit = 11.f * igGetFontSize(), w = .84f * unit, h = .7f * unit;
  for (int style = 0; style <= 2; ++style) {
    const int index = style ? bike_style_find(type, style) : -1;
    if (style && !style_has_art(game->engine, index)) continue;
    if (style) igSameLine(0.f, 8.f);
    igPushID_Int(style);
    const bool clicked = igInvisibleButton("style", (ImVec2){w, h}, 0);
    const bool hovered = igIsItemHovered(0);
    const ImVec2_c lo = igGetItemRectMin(), hi = igGetItemRectMax();
    ImDrawList *dl = igGetWindowDrawList();
    ImDrawList_AddRectFilled(dl, lo, hi, igGetColorU32_Col(hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg, 1.f), 4.f, 0);
    ImDrawList_PushClipRect(dl, lo, hi, true);
    draw_style_picture(game, dl, current, index, (ImVec2){(lo.x + hi.x) * .5f, hi.y - .05f * unit}, unit);
    ImDrawList_PopClipRect(dl);
    char number[4];
    snprintf(number, sizeof(number), "%d", style + 1);
    ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + 6.f, lo.y + 3.f}, 0xFFFFFFFFu, number, NULL);
    if (style == shown) ImDrawList_AddRect(dl, lo, hi, igGetColorU32_Col(ImGuiCol_CheckMark, 1.f), 4.f, 0, 2.f);
    igPopID();
    if (!clicked) continue;
    if (style != shown && game->engine->set_starting_int) game->engine->set_starting_int(player, "bike_style", style ? type * 10 + style : 0);
    igCloseCurrentPopup();
  }
  igEndPopup();
}

static void player_panel(ft_game *game, const ft_ui_frame *frame) {
  if (!igBegin(BR_PANEL_PLAYER, NULL, ImGuiWindowFlags_NoFocusOnAppearing)) {
    igEnd();
    return;
  }
  const int32_t player = frame->state.selected_player;
  if (player < 0 || !game->current_level) {
    igTextDisabled(game->current_level ? "No player track selected." : "No track loaded.");
    igEnd();
    return;
  }
  const int32_t current = track_bike(game, player);
  /* The track's starting state: in Bike Race, only its bike, picked from the list. */
  if (!igCollapsingHeader_TreeNodeFlags("Starting state", ImGuiTreeNodeFlags_DefaultOpen)) {
    igEnd();
    return;
  }
  igText("Bike: %s", br_bike_get(current)->name);
  bike_style_button(game, player, current);

  int modded = 0;
  for (int32_t i = 0; i < br_bike_count(); ++i) modded += bike_is_modded(i) ? 1 : 0;
  if (modded == 0 && g_bike_list_modded == 1) g_bike_list_modded = 0;
  const bool imported = br_bikes_imported() && !g_builtin_list;
  igRadioButton_IntPtr(imported ? "Vanilla" : "Built-in", &g_bike_list_modded, 0);
  if (igIsItemHovered(0))
    igSetTooltip(imported ? "The game's own bikes." : "Import the APK to get every bike in it, modded bikes included.");
  if (modded > 0) {
    igSameLine(0.f, 12.f);
    char modded_label[32];
    snprintf(modded_label, sizeof(modded_label), "Modded (%d)", modded);
    igRadioButton_IntPtr(modded_label, &g_bike_list_modded, 1);
    if (igIsItemHovered(0)) igSetTooltip("Bikes added from other APKs, in the order they were added.");
  }
  igSameLine(0.f, 12.f);
  char custom_label[32];
  snprintf(custom_label, sizeof(custom_label), "Custom (%d)", br_custom_count());
  igRadioButton_IntPtr(custom_label, &g_bike_list_modded, 2);
  if (igIsItemHovered(0)) igSetTooltip("Test bikes: Bike Race Deluxe's Phase Bike, the Bike Race Offline Magnet, Monster and Plane bikes, and the bikes made with Create bike.");

  /* As wide as the panel: the number column fits its text and the bike column takes the rest, so the
   * rows follow the panel's width while the text keeps its size. */
  const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit;
  if (igBeginTable("bikes", 2, flags, (ImVec2){0, 0}, 0)) {
    igTableSetupColumn(g_bike_list_modded == 2 ? "Code" : g_bike_list_modded ? "Mod #" : "Type", ImGuiTableColumnFlags_WidthFixed, 0, 0);
    igTableSetupColumn("Bike", ImGuiTableColumnFlags_WidthStretch, 0, 0);
    igTableHeadersRow();
    char number[24];
    if (g_bike_list_modded == 2) {
      for (int32_t k = 0; k < br_custom_count(); ++k) {
        snprintf(number, sizeof(number), "%d", BR_BIKE_CUSTOM_BASE + k);
        bike_picker_row(game, player, current, number, BR_CUSTOM_INDEX + k, -1);
      }
    } else if (!br_bikes_imported()) {
      for (int32_t i = 0; i < br_bike_count(); ++i) {
        snprintf(number, sizeof(number), "%d", i);
        bike_picker_row(game, player, current, number, i, -1);
      }
    } else if (g_bike_list_modded) {
      for (int32_t n = 1;; ++n) {
        const int32_t i = bike_modded_index(n);
        if (i < 0) break;
        snprintf(number, sizeof(number), "%d", n);
        bike_picker_row(game, player, current, number, i, -1);
      }
    } else {
      int32_t top = -1;
      for (int32_t i = 0; i < br_bike_count(); ++i)
        if (!bike_is_modded(i) && br_bike_get(i)->game_type < BR_IOS_TYPE && br_bike_get(i)->game_type > top)
          top = br_bike_get(i)->game_type;
      for (int32_t type = 0; type <= top; ++type) {
        const int32_t index = bike_shown_version(bike_vanilla_index(type), current);
        snprintf(number, sizeof(number), "%d", index >= 0 ? br_bike_get(index)->game_type : type);
        bike_picker_row(game, player, current, number, index, type);
      }
    }
    igEndTable();
  }
  if (g_bike_list_modded == 2) custom_bike_editor(game, player, current);

  /* The game's remote setting from 8.33.0; it decides how the whole project rides. */
  bool hanging_fix = br_hanging_fix();
  if (igCheckbox("Ghost hanging fix", &hanging_fix)) {
    br_set_hanging_fix(hanging_fix);
    if (game->engine->invalidate_simulation) game->engine->invalidate_simulation(0);
    if (game->engine->mark_dirty) game->engine->mark_dirty();
  }
  if (igIsItemHovered(0))
    igSetTooltip("Bike Race 8.33.0's ghost hanging fix (the remote setting ghost_hanging_fix_enabled): an unbreakable "
                 "bike without head collision (Ghost, Ultra, Phantom...) that has a line between its rider and both "
                 "wheels for 0.4 s is flipped over that line. Off by default, as the game is when it cannot fetch the "
                 "setting; tick it only if the real game does this flip. For the whole project.");
  igEnd();
}

/* ---- game, project data ------------------------------------------------------ */

static ft_game *game_create(const ft_engine_api *engine) {
  ft_game *game = (ft_game *)calloc(1, sizeof(ft_game));
  if (!game) return NULL;
  game->engine = engine;
  g_edit_game = game;
  for (uint32_t i = 0; i < sizeof(game->recent) / sizeof(game->recent[0]); ++i) game->recent[i].world = -1;
  game->render_game_assets = true;
  game->render_background_asset = true;
  game->render_track_asset = true;
  game->render_solid_ground = true;
  game->render_hitboxes = true;
  game->render_tilt_indicator = true;
  load_index(engine);
  if (engine && engine->log) {
    char msg[128];
    snprintf(msg, sizeof(msg), "Bike Race module ready, %d tracks found.", g_index_count < 0 ? 0 : g_index_count);
    engine->log(FT_LOG_INFO, "BikeRace", msg);
  }
  return game;
}

static void game_destroy(ft_game *game) {
  if (game && g_edit_game == game) g_edit_game = NULL;
  if (game) {
    if (game->engine && game->engine->pipeline_destroy) game->engine->pipeline_destroy(game->track_pipeline);
    bike_sprites_destroy(game->engine);
    phase_body_destroy(game->engine);
    overlay_fonts_destroy(game->engine);
    br_ucl_shutdown(game->engine);
  }
  free(game);
}

/* ---- project data: each track's bike -------------------------------------------------
 *
 * A track's bike is its number in the bike list (the starting state's "bike"), and the list can
 * change: a reimport drops added bikes, mods are added in another order. So a project also keeps,
 * for every track, the bike's id ("santa_hog@gensigned") and physics as they were when it was
 * saved. When a project opens and the bike now at that number rides differently, the user is asked
 * which bike to use instead (or to keep riding the saved one).
 *
 * Layout ("BRPJ", little-endian): u32 version (2), u32 record count, then per record:
 * i32 track, i32 bike number, u16 + bytes id, u16 + bytes name, f32 top speed, power, brake, lean
 * gain, wheel torque, front x, rear x, gravity x, gravity y, level multiplier, u8 unbreakable, body
 * collides, reverse, all-wheel, i32 extra chances, i32 game type. Version 1 is the header alone.
 * Version 3 adds to each record u8 ability (br_ability), u8 tuned and the 12 f32 of br_bike_tuning, then after the
 * records the custom bikes made with Create bike: u32 count, then per bike u16 + bytes name and the
 * same stats as a record (from top speed on). Version 4 adds u8 ghost hanging fix (br_set_hanging_fix)
 * at the end; a project from before it rides without the fix, as the game did then. Version 5 is the same
 * layout with the offline bikes in custom slots 1-3: the saved custom bikes start at slot 4 (before, at 1).
 * Version 6 is the same with the Phase Monster Plane bike in slot 4: they start at slot 5. Version 7 adds the
 * Phase Magnet Plane bike in slot 5: they start at slot 6. Version 8 adds u8 tilt rounding (br_set_tilt_rounding)
 * at the end; a project from before it was made without.
 * Version 9 adds the game version it was made with, 24 bytes padded with zeros, at the end. Version 10, only
 * written for a level uploaded with the track editor, has its share code (8 bytes) after the ghost hanging fix. */

#define BR_MAX_TRACK_BIKES 256

typedef struct track_bike_record {
  int32_t track, index;
  char id[64], name[128];
  br_bike_params params; /* id and name point at the fields above */
} track_bike_record;

static track_bike_record g_saved_bikes[BR_MAX_TRACK_BIKES];
static int g_saved_bike_count;
static bool g_bike_check_pending;
static track_bike_record g_mismatches[BR_MAX_TRACK_BIKES];
static int g_mismatch_count;
static int32_t g_mismatch_choice = -1;
static int32_t g_custom_shift; /* custom slots an opened project's own custom bikes moved up by (see project_load) */
static int32_t g_custom_from;  /* and the first slot they had there */

static bool has_suffix(const char *s, const char *suffix);
struct track_bike_record;
static int32_t bike_add_saved(const struct track_bike_record *rec);

/* The values that decide how a bike rides (not its art or name). */
static bool bike_physics_equal(const br_bike_params *a, const br_bike_params *b) {
  if (a->ability != b->ability || a->tuned != b->tuned) return false;
  if (a->time_scale != b->time_scale) return false;
  if (a->tuned && memcmp(&a->tune, &b->tune, sizeof(a->tune)) != 0) return false;
  return a->top_speed == b->top_speed && a->power == b->power && a->brake == b->brake && a->lean_gain == b->lean_gain &&
         a->front_x == b->front_x && a->rear_x == b->rear_x && a->gravity.x == b->gravity.x && a->gravity.y == b->gravity.y &&
         a->level_mult == b->level_mult && a->unbreakable == b->unbreakable && a->body_collides == b->body_collides &&
         a->reverse == b->reverse && a->all_wheel == b->all_wheel;
}

typedef struct byte_writer {
  uint8_t *out;
  size_t size, cap;
} byte_writer;

static void put(byte_writer *w, const void *data, size_t n) {
  if (w->out && w->size + n <= w->cap) memcpy(w->out + w->size, data, n);
  w->size += n;
}
static void put_u32(byte_writer *w, uint32_t v) { put(w, &v, 4); }
static void put_f32(byte_writer *w, float v) { put(w, &v, 4); }
static void put_str(byte_writer *w, const char *s) {
  const uint16_t n = (uint16_t)(s ? strlen(s) : 0);
  put(w, &n, 2);
  put(w, s, n);
}

/* A bike's stats as a project keeps them (version 3), from top speed on. */
static void put_bike_stats(byte_writer *w, const br_bike_params *b) {
  const float f[] = {b->top_speed, b->power, b->brake, b->lean_gain, b->wheel_torque,
                     b->front_x, b->rear_x, b->gravity.x, b->gravity.y, b->level_mult};
  for (size_t k = 0; k < sizeof(f) / sizeof(f[0]); ++k) put_f32(w, f[k]);
  const uint8_t flags[4] = {b->unbreakable, b->body_collides, b->reverse, b->all_wheel};
  put(w, flags, 4);
  put_u32(w, (uint32_t)b->extra_chances);
  put_u32(w, (uint32_t)b->game_type);
  const uint8_t extra[2] = {b->ability, b->tuned};
  put(w, extra, 2);
  const br_bike_tuning *t = &b->tune;
  const float tf[] = {t->rider_mass, t->front_mass, t->rear_mass, t->frame_stiffness, t->frame_damping, t->ground_stiffness,
                      t->ground_damping, t->wheel_radius, t->rider_height, t->crash_radius, t->head_margin, t->wheel_margin};
  for (size_t k = 0; k < sizeof(tf) / sizeof(tf[0]); ++k) put_f32(w, tf[k]);
}

static size_t project_save(ft_game *game, void *out, size_t out_size) {
  byte_writer w = {(uint8_t *)out, 0, out ? out_size : 0};
  put(&w, "BRPJ", 4);
  put_u32(&w, g_uploaded_code[0] ? 10 : 9);
  const ft_engine_api *api = game ? game->engine : NULL;
  uint32_t count = 0;
  const size_t count_at = w.size;
  put_u32(&w, 0);
  if (api && api->timeline_world_count && api->timeline_world_info && api->timeline_player_track) {
    for (uint32_t wi = 0; wi < api->timeline_world_count(); ++wi) {
      ft_timeline_world_info info = {.struct_size = sizeof(info)};
      if (!api->timeline_world_info(wi, &info)) continue;
      for (uint32_t p = 0; p < info.player_count; ++p) {
        const int32_t track = api->timeline_player_track(wi, p);
        if (track < 0) continue;
        const int32_t index = track_bike(game, track);
        const br_bike_params *b = br_bike_get(index);
        put_u32(&w, (uint32_t)track);
        put_u32(&w, (uint32_t)index);
        put_str(&w, b->id);
        put_str(&w, b->name);
        put_bike_stats(&w, b);
        ++count;
      }
    }
  }
  if (w.out && count_at + 4 <= w.cap) memcpy(w.out + count_at, &count, 4);
  /* the custom bikes (the fixed slots are always there) */
  put_u32(&w, (uint32_t)(br_custom_count() - BR_CUSTOM_FIXED));
  for (int32_t k = BR_CUSTOM_FIXED; k < br_custom_count(); ++k) {
    const br_bike_params *b = br_custom_get(k);
    put_str(&w, b->name);
    put_bike_stats(&w, b);
  }
  const uint8_t hanging_fix = br_hanging_fix();
  put(&w, &hanging_fix, 1);
  if (g_uploaded_code[0]) put(&w, g_uploaded_code, sizeof(g_uploaded_code));
  const uint8_t tilt_rounding = br_tilt_rounding();
  put(&w, &tilt_rounding, 1);
  char made_with[BR_VERSION_SIZE] = {0};
  snprintf(made_with, sizeof(made_with), "%s", g_project_version);
  put(&w, made_with, sizeof(made_with));
  if (out && w.size > out_size) return 0;
  return w.size;
}

typedef struct byte_reader {
  const uint8_t *p, *end;
  bool ok;
} byte_reader;

static void take(byte_reader *r, void *out, size_t n) {
  if (!r->ok || (size_t)(r->end - r->p) < n) {
    r->ok = false;
    memset(out, 0, n);
    return;
  }
  memcpy(out, r->p, n);
  r->p += n;
}
static uint32_t take_u32(byte_reader *r) {
  uint32_t v;
  take(r, &v, 4);
  return v;
}
static float take_f32(byte_reader *r) {
  float v;
  take(r, &v, 4);
  return v;
}
static void take_str(byte_reader *r, char *out, size_t size) {
  uint16_t n = 0;
  take(r, &n, 2);
  if (!r->ok || (size_t)(r->end - r->p) < n) {
    r->ok = false;
    out[0] = 0;
    return;
  }
  const size_t keep = n < size ? n : size - 1;
  memcpy(out, r->p, keep);
  out[keep] = 0;
  r->p += n;
}

static void take_bike_stats(byte_reader *r, br_bike_params *b, uint32_t version) {
  b->top_speed = take_f32(r);
  b->power = take_f32(r);
  b->brake = take_f32(r);
  b->lean_gain = take_f32(r);
  b->wheel_torque = take_f32(r);
  b->front_x = take_f32(r);
  b->rear_x = take_f32(r);
  b->gravity.x = take_f32(r);
  b->gravity.y = take_f32(r);
  b->level_mult = take_f32(r);
  uint8_t flags[4];
  take(r, flags, 4);
  b->unbreakable = flags[0] != 0;
  b->body_collides = flags[1] != 0;
  b->reverse = flags[2] != 0;
  b->all_wheel = flags[3] != 0;
  b->extra_chances = (int32_t)take_u32(r);
  b->game_type = (int32_t)take_u32(r);
  br_bike_tuning_default(&b->tune);
  if (version < 3) return;
  uint8_t extra[2];
  take(r, extra, 2);
  b->ability = extra[0] < BR_ABILITY_COUNT ? extra[0] : BR_ABILITY_NONE;
  b->tuned = extra[1] != 0;
  br_bike_tuning *t = &b->tune;
  float *tf[] = {&t->rider_mass, &t->front_mass, &t->rear_mass, &t->frame_stiffness, &t->frame_damping, &t->ground_stiffness,
                 &t->ground_damping, &t->wheel_radius, &t->rider_height, &t->crash_radius, &t->head_margin, &t->wheel_margin};
  for (size_t k = 0; k < sizeof(tf) / sizeof(tf[0]); ++k) *tf[k] = take_f32(r);
}

static bool project_load(ft_game *game, const void *data, size_t size) {
  (void)game;
  g_saved_bike_count = 0;
  g_bike_check_pending = false;
  g_mismatch_count = 0;
  br_custom_reset(); /* custom bikes belong to the project */
  g_custom_shift = 0;
  br_set_hanging_fix(false); /* off unless ticked: the game's own default for the remote setting */
  const bool fits = g_project_fits;
  g_project_fits = false;
  g_project_tilt = true;
  g_uploaded_code[0] = '\0';
  br_set_tilt_rounding(fits && g_apk_rounds_tilt);
  snprintf(g_project_version, sizeof(g_project_version), "%.23s", fits ? g_apk_version : "");
  if (!data || size < 8 || memcmp(data, "BRPJ", 4) != 0) return false;
  byte_reader r = {(const uint8_t *)data + 4, (const uint8_t *)data + size, true};
  const uint32_t version = take_u32(&r);
  if (version < 4) br_set_hanging_fix(false); /* saved before 8.33.0 */
  if (version == 1) return true; /* saved before bikes were kept: nothing to check */
  if (version < 2 || version > 10) return false;
  /* saved before fixed bikes were added: its own custom bikes (from slot 1 before version 5, 4 in version 5,
   * 5 in version 6) move up to slot BR_CUSTOM_FIXED */
  g_custom_from = version < 5 ? 1 : version == 5 ? 4 : version == 6 ? 5 : BR_CUSTOM_FIXED;
  g_custom_shift = BR_CUSTOM_FIXED - g_custom_from;
  const uint32_t count = take_u32(&r);
  for (uint32_t i = 0; i < count && r.ok; ++i) {
    track_bike_record rec;
    memset(&rec, 0, sizeof(rec));
    rec.track = (int32_t)take_u32(&r);
    rec.index = (int32_t)take_u32(&r);
    take_str(&r, rec.id, sizeof(rec.id));
    take_str(&r, rec.name, sizeof(rec.name));
    take_bike_stats(&r, &rec.params, version);
    if (strncmp(rec.id, BR_IOS_RAINBOW_ID, strlen(BR_IOS_RAINBOW_ID)) == 0) rec.params.time_scale = 1.68f; /* (not in the stats) */
    if (r.ok && g_saved_bike_count < BR_MAX_TRACK_BIKES) g_saved_bikes[g_saved_bike_count++] = rec;
  }
  if (version >= 3) {
    const uint32_t customs = take_u32(&r);
    for (uint32_t i = 0; i < customs && r.ok; ++i) {
      char name[96];
      take_str(&r, name, sizeof(name));
      br_bike_params b;
      memset(&b, 0, sizeof(b));
      take_bike_stats(&r, &b, version);
      if (r.ok) br_custom_add(&b, name);
    }
  }
  if (version >= 4) {
    uint8_t hanging_fix = 1;
    take(&r, &hanging_fix, 1);
    br_set_hanging_fix(hanging_fix != 0);
  }
  if (version >= 10) {
    take(&r, g_uploaded_code, sizeof(g_uploaded_code));
    g_uploaded_code[6] = '\0';
  }
  if (version >= 8) {
    uint8_t tilt_rounding = 0;
    take(&r, &tilt_rounding, 1);
    if (!fits) br_set_tilt_rounding(tilt_rounding != 0);
  }
  if (version >= 9) {
    char made_with[BR_VERSION_SIZE];
    take(&r, made_with, sizeof(made_with));
    made_with[sizeof(made_with) - 1] = '\0';
    if (!fits) snprintf(g_project_version, sizeof(g_project_version), "%s", made_with);
  }
  if (!r.ok) {
    g_saved_bike_count = 0;
    br_custom_reset();
    return false;
  }
  g_bike_check_pending = g_saved_bike_count > 0;
  return true;
}

/* Whether a project may open with the imported game, asked by the editor before it opens one for somebody
 * to work on (not for runs from the command line, which replay it as it was made): only with the exact
 * version it was made with. One from before the version was kept goes by its tilt: 8.33.0 and newer round
 * it, and a run made without rides differently there. `inputs` are all of the project's input records, in
 * `lists` lists; such a project whose tilts are all rounded ones, as the editor stores them (to 0.001
 * degrees), opens with any version. Once saved it is for the version it was opened with. Returns true with
 * the reason when the project may not open. */
FT_GAME_EXPORT bool br_edit_project_refused(const void *data, size_t size, const void *const *inputs, const uint32_t *counts,
                                            uint32_t lists, char *why, size_t why_size) {
  g_project_fits = false;
  if (g_edit_game) load_index(g_edit_game->engine); /* (the imported version, if nothing has read it yet) */
  const uint8_t *p = (const uint8_t *)data;
  uint32_t version = 0;
  if (p && size >= 9 + BR_VERSION_SIZE && memcmp(p, "BRPJ", 4) == 0) memcpy(&version, p + 4, 4);
  char yours[96];
  if (g_apk_version[0]) snprintf(yours, sizeof(yours), "Your imported APK is %s.", g_apk_version);
  else snprintf(yours, sizeof(yours), "The version of your imported APK is not known (it is %s 8.33.0).", g_apk_rounds_tilt ? "at least" : "older than");

  if (version >= 9 && p[size - BR_VERSION_SIZE]) {
    char made_with[BR_VERSION_SIZE];
    memcpy(made_with, p + size - BR_VERSION_SIZE, sizeof(made_with));
    made_with[sizeof(made_with) - 1] = '\0';
    if (strncmp(made_with, g_apk_version, sizeof(made_with) - 1) == 0) {
      g_project_fits = true;
      return false;
    }
    snprintf(why, why_size, "This TAS was made with Bike Race %s. %s\n\nTo make it work, remove the current APK and import one with the right version (%s).",
             made_with, yours, made_with);
    return true;
  }

  /* before version 8 no project was made with the rounding */
  const bool rounded = version >= 9 ? p[size - BR_VERSION_SIZE - 1] != 0 : version == 8 && p[size - 1] != 0;
  bool fits = rounded == g_apk_rounds_tilt;
  if (!fits) {
    fits = true;
    for (uint32_t i = 0; i < lists && fits; ++i)
      for (uint32_t k = 0; k < counts[i] && fits; ++k) {
        br_input_record rec;
        memcpy(&rec, (const uint8_t *)inputs[i] + k * sizeof(rec), sizeof(rec));
        const float exact = br_tilt_convert(rec.tilt_deg, false), stepped = br_tilt_convert(rec.tilt_deg, true);
        fits = exact == stepped || (version < 8 && fabs(asin(exact) - asin(stepped)) <= 0.001 * (3.141592653589793 / 180.0));
      }
  }
  g_project_fits = fits;
  if (fits) return false;
  snprintf(why, why_size, "This TAS was made with Bike Race %s. %s\n\nTo make it work, remove the current APK and import one with the right version (%s).",
           rounded ? "8.33.0 or newer" : "8.32.0 or older", yours, rounded ? "8.33.0 or newer" : "8.32.0");
  return true;
}

/* After a project opens (once its timeline exists): the tracks whose bike number now rides
 * differently from the bike saved with it. */
static void bike_check_run(ft_game *game) {
  if (!g_bike_check_pending || !game || !game->engine) return;
  const ft_engine_api *api = game->engine;
  if (!api->timeline_world_count || api->timeline_world_count() == 0) return;
  g_bike_check_pending = false;
  g_mismatch_count = 0;
  for (int i = 0; i < g_saved_bike_count; ++i) {
    track_bike_record *rec = &g_saved_bikes[i];
    int32_t now = track_bike(game, rec->track);
    /* A project from before some fixed bikes: its custom bike k (code 2000 + k, k >= g_custom_from) moved up. */
    if (g_custom_shift > 0 && rec->index >= BR_CUSTOM_INDEX + g_custom_from && rec->index < BR_CUSTOM_INDEX + BR_MAX_CUSTOM) {
      const int32_t old = rec->index;
      rec->index += g_custom_shift;
      if (now == old && bike_is_custom(rec->index) && game->engine->set_starting_int &&
          game->engine->set_starting_int(rec->track, "bike", bike_code(rec->index)))
        now = rec->index;
    }
    if (has_suffix(rec->id, "@saved")) {
      /* "Keep saved stats" from an earlier session: the project kept the bike's stats, so it is put
       * back in the list (or found there) and the track rides it again, whatever code it gets now. */
      const int32_t added = bike_add_saved(rec);
      if (added < 0) continue;
      if (now != added && game->engine->set_starting_int) game->engine->set_starting_int(rec->track, "bike", bike_code(added));
      continue;
    }
    if (rec->params.game_type >= BR_IOS_TYPE) {
      /* The iOS bikes come after the imported ones, so their number moves when bikes are added or removed. */
      const int32_t ios = bike_vanilla_index(rec->params.game_type);
      if (ios >= 0 && bike_physics_equal(br_bike_get(ios), &rec->params)) {
        if (now != ios && game->engine->set_starting_int) game->engine->set_starting_int(rec->track, "bike", bike_code(ios));
        continue;
      }
    }
    if (now == rec->index && (rec->index < br_bike_count() || bike_is_custom(now)) && bike_physics_equal(br_bike_get(now), &rec->params))
      continue;
    g_mismatches[g_mismatch_count++] = *rec;
  }
  g_mismatch_choice = -1;
}

/* The bike most likely meant: the same id, else the same physics, else the saved number. */
static int32_t bike_best_match(const track_bike_record *rec) {
  for (int32_t i = 0; i < br_bike_count(); ++i) {
    const br_bike_params *b = br_bike_get(i);
    if (b->id && strcmp(b->id, rec->id) == 0 && bike_physics_equal(b, &rec->params)) return i;
  }
  for (int32_t i = 0; i < br_bike_count(); ++i)
    if (bike_physics_equal(br_bike_get(i), &rec->params)) return i;
  for (int32_t i = 0; i < br_bike_count(); ++i) {
    const br_bike_params *b = br_bike_get(i);
    if (b->id && strcmp(b->id, rec->id) == 0) return i;
  }
  return rec->index < br_bike_count() ? rec->index : 0;
}

/* Adds the saved bike to this session's bike list (drawn as the bike with its id when there is one, else with
 * Regular art) and returns its number; one
 * already added (the same "@saved" id and stats) is used again. */
static int32_t bike_add_saved(const track_bike_record *rec) {
  char saved_id[96];
  snprintf(saved_id, sizeof(saved_id), "%s@saved", rec->id[0] ? rec->id : "bike");
  {
    char *at = strchr(saved_id, '@');
    if (at && at != strrchr(saved_id, '@')) memmove(at, strrchr(saved_id, '@'), strlen(strrchr(saved_id, '@')) + 1);
  }
  for (int32_t i = 0; i < br_bike_count(); ++i) {
    const br_bike_params *b = br_bike_get(i);
    if (b->id && strcmp(b->id, saved_id) == 0 && bike_physics_equal(b, &rec->params)) return i;
  }
  const int32_t n = br_bike_count();
  const bool builtin = !br_bikes_imported() || g_builtin_list;
  br_bike_params *list = (br_bike_params *)calloc((size_t)n + 1, sizeof(*list));
  char **strings = (char **)calloc((size_t)(n + 1) * 2, sizeof(*strings));
  if (!list || !strings) {
    free(list);
    free(strings);
    return -1;
  }
  /* br_bikes_set frees the current list before copying: the copy owns its strings */
  for (int32_t i = 0; i < n; ++i) {
    list[i] = *br_bike_get(i);
    strings[2 * i] = strdup(list[i].id ? list[i].id : "");
    strings[2 * i + 1] = strdup(list[i].name ? list[i].name : "");
    list[i].id = strings[2 * i];
    list[i].name = strings[2 * i + 1];
  }
  char name[160];
  const char *base = rec->name[0] ? rec->name : rec->id;
  if (has_suffix(base, " (saved stats)")) snprintf(name, sizeof(name), "%s", base);
  else snprintf(name, sizeof(name), "%s (saved stats)", base);
  list[n] = rec->params;
  /* the "@saved" id makes it an added bike, so its bike code (1000 + n) names it and not the vanilla
   * bike of the same game type */
  strings[2 * n] = strdup(saved_id);
  strings[2 * n + 1] = strdup(name);
  list[n].id = strings[2 * n];
  list[n].name = strings[2 * n + 1];
  br_bikes_set(list, n + 1);
  if (builtin && !g_builtin_list) {
    g_builtin_list = true;
    g_builtin_n = n;
  }
  /* drawn as the bike it was saved as when that bike is still in the list (only its stats changed), else Regular */
  if (n < BR_MAX_BIKES && g_visual_count > 0) {
    br_bike_visual look = g_visuals[0];
    for (int32_t i = 0; i < n && i < g_visual_count; ++i) {
      const br_bike_params *b = br_bike_get(i);
      if (b->id && strcmp(b->id, rec->id) == 0) {
        look = g_visuals[i];
        break;
      }
    }
    for (int32_t i = g_visual_count; i < n; ++i) g_visuals[i] = g_visuals[0];
    g_visuals[n] = look;
    if (g_visual_count < n + 1) g_visual_count = n + 1;
    g_bike_sprites[n].state = 0;
  }
  for (int32_t i = 0; i < 2 * (n + 1); ++i) free(strings[i]);
  free(strings);
  free(list);
  return n;
}

/* For frametee --check-finish and --render-video, where nobody can answer the "Bike mismatch" box: puts every
 * track whose bike number now rides differently from the bike saved with it (bikes added in another order, a
 * reimport, a mod that is gone) back on that bike. The bike with the same id and stats, else the same id as it is
 * now, else one with the same stats, else the saved stats themselves (as "Keep saved stats"), so the run replays as it was made. Returns how
 * many tracks were changed. */
static int fix_bikes(bool saved_stats_first);
FT_GAME_EXPORT int br_edit_fix_bikes(void) { return fix_bikes(false); }
/* The same, but a bike whose stats changed since the run was saved rides its saved stats (frametee
 * --saved-bike-stats): the run as it was made, on older physics. */
FT_GAME_EXPORT int br_edit_fix_bikes_saved(void) { return fix_bikes(true); }

static int fix_bikes(bool saved_stats_first) {
  ft_game *game = g_edit_game;
  if (!game || !game->engine || !game->engine->set_starting_int) return 0;
  bike_check_run(game);
  int fixed = 0;
  for (int k = 0; k < g_mismatch_count; ++k) {
    const track_bike_record *rec = &g_mismatches[k];
    int32_t pick = -1;
    for (int32_t i = 0; i < br_bike_count() && pick < 0; ++i) {
      const br_bike_params *b = br_bike_get(i);
      if (b->id && strcmp(b->id, rec->id) == 0 && bike_physics_equal(b, &rec->params)) pick = i;
    }
    if (pick < 0 && saved_stats_first) pick = bike_add_saved(rec);
    /* the same bike as it is now (a game update may have changed its stats: the run is checked as the game is now) */
    for (int32_t i = 0; i < br_bike_count() && pick < 0; ++i) {
      const br_bike_params *bike = br_bike_get(i);
      if (bike->id && strcmp(bike->id, rec->id) == 0) pick = i;
    }
    const bool changed = pick >= 0 && !bike_physics_equal(br_bike_get(pick), &rec->params);
    for (int32_t i = 0; i < br_bike_count() && pick < 0; ++i)
      if (bike_physics_equal(br_bike_get(i), &rec->params)) pick = i;
    if (pick < 0) pick = bike_add_saved(rec);
    const int32_t now = track_bike(game, rec->track);
    if (game->engine->log) {
      char line[512];
      snprintf(line, sizeof(line), "Track %d was saved on %s (#%d, %s), starts on #%d; #%d is now %s: riding %s (#%d)%s.", rec->track + 1, rec->name,
               rec->index, rec->id, now, rec->index, rec->index < br_bike_count() ? br_bike_get(rec->index)->name : "nothing",
               pick >= 0 ? br_bike_get(pick)->name : "?", pick, changed ? ", whose stats changed since" : "");
      game->engine->log(FT_LOG_INFO, "BikeRace", line);
    }
    if (pick >= 0 && game->engine->set_starting_int(rec->track, "bike", bike_code(pick))) ++fixed;
  }
  g_mismatch_count = 0;
  return fixed;
}

/* "A bike mismatch was detected": which bike the track should start on. */
static void bike_mismatch_ui(ft_game *game) {
  bike_check_run(game);
  if (g_mismatch_count == 0) return;
  track_bike_record *rec = &g_mismatches[0];
  if (!igIsPopupOpen_Str("Bike mismatch", 0)) igOpenPopup_Str("Bike mismatch", 0);
  igSetNextWindowSize((ImVec2){720.f, 0.f}, ImGuiCond_Appearing);
  if (!igBeginPopupModal("Bike mismatch", NULL, 0)) return;
  if (g_mismatch_choice < 0 || g_mismatch_choice >= br_bike_count()) g_mismatch_choice = bike_best_match(rec);
  const br_bike_params *now = br_bike_get(rec->index);
  if (rec->index < br_bike_count())
    igTextWrapped("Track %d was saved riding %s (%s), but the bike with that number is now %s%s. Which bike should "
                  "the track start on?",
                  rec->track + 1, rec->name, rec->id, now->name, strcmp(now->name, rec->name) == 0 ? " with different stats" : "");
  else
    igTextWrapped("Track %d was saved riding %s (%s), but there is no bike with that number now. Which bike should the "
                  "track start on?",
                  rec->track + 1, rec->name, rec->id);
  igSpacing();
  igTextDisabled("Pick the bike the track should start on (the likeliest match is selected):");
  if (igBeginTable("mismatch_bikes", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY,
                   (ImVec2){0.f, 300.f}, 0)) {
    igTableSetupScrollFreeze(0, 1);
    igTableSetupColumn("Bike code", 0, 0, 0);
    igTableSetupColumn("Bike", 0, 0, 0);
    igTableSetupColumn("Top speed", 0, 0, 0);
    igTableSetupColumn("Power / brake", 0, 0, 0);
    igTableSetupColumn("Gravity", 0, 0, 0);
    igTableHeadersRow();
    for (int32_t i = 0; i < br_bike_count(); ++i) {
      const br_bike_params *b = br_bike_get(i);
      igTableNextRow(0, 0);
      igTableNextColumn();
      char code[24], label[48];
      bike_code_label(i, code, sizeof(code));
      snprintf(label, sizeof(label), "%s##mm%d", code, i);
      if (igSelectable_Bool(label, g_mismatch_choice == i, ImGuiSelectableFlags_SpanAllColumns, (ImVec2){0.f, 0.f})) g_mismatch_choice = i;
      igTableNextColumn();
      igText("%s%s", b->name, bike_physics_equal(b, &rec->params) ? "  (same stats as saved)" : "");
      igTableNextColumn();
      igText("%.1f", b->top_speed);
      igTableNextColumn();
      igText("%.1f / %.1f", b->power, b->brake);
      igTableNextColumn();
      igText("%.1f", -b->gravity.y);
    }
    igEndTable();
  }
  igSpacing();
  bool done = false;
  if (igButton("Change bike", (ImVec2){0.f, 0.f})) {
    if (game->engine->set_starting_int) game->engine->set_starting_int(rec->track, "bike", bike_code(g_mismatch_choice));
    done = true;
  }
  igSameLine(0.f, 8.f);
  if (igButton("Keep saved stats", (ImVec2){0.f, 0.f})) {
    const int32_t added = bike_add_saved(rec);
    if (added >= 0 && game->engine->set_starting_int) game->engine->set_starting_int(rec->track, "bike", bike_code(added));
    done = true;
  }
  if (igIsItemHovered(0)) igSetTooltip("Ride the bike exactly as it was saved (with Regular art). The project keeps it: it is added\n"
                                       "back by itself each time the project opens.");
  igSameLine(0.f, 8.f);
  if (igButton("Leave as is", (ImVec2){0.f, 0.f})) done = true;
  if (done) {
    memmove(&g_mismatches[0], &g_mismatches[1], sizeof(g_mismatches[0]) * (size_t)(g_mismatch_count - 1));
    --g_mismatch_count;
    g_mismatch_choice = -1;
    igCloseCurrentPopup();
  }
  igEndPopup();
}

/* ---- start screen ------------------------------------------------------------ */

/* A track picture for its button: the segments thinned to what a small box can show, kept in
 * game units relative to the track's lower-left corner. Read lazily, the first time a world is
 * opened. */
typedef struct track_thumb {
  int state; /* 0 not read, 1 ready, -1 unreadable */
  br_vec *lines; /* pairs of points */
  int line_count;
  br_vec size;   /* extent of the picture */
  br_vec start, finish;
} track_thumb;

static track_thumb g_thumbs[BR_MAX_LEVELS];
static int g_pack_open = -1; /* the level pack (world) the start screen shows the levels of, -1 for the packs */

static void thumb_load(const ft_engine_api *engine, int index) {
  track_thumb *th = &g_thumbs[index];
  th->state = -1;
  char rel[96], path[1024];
  snprintf(rel, sizeof(rel), "tracks/%s", g_index[index].file);
  engine->resolve_data_path(rel, path, sizeof(path));
  void *data = NULL;
  size_t size = 0;
  if (!engine->read_file(path, &data, &size) || !data) return;
  br_track t;
  memset(&t, 0, sizeof(t));
  const bool ok = br_track_load(&t, (const uint8_t *)data, size);
  engine->free_file_data(data);
  if (!ok) return;

  br_vec lo = t.min, hi = t.max;
  const br_vec marks[2] = {t.start, t.finish};
  for (int k = 0; k < 2; ++k) {
    if (marks[k].x < lo.x) lo.x = marks[k].x;
    if (marks[k].y < lo.y) lo.y = marks[k].y;
    if (marks[k].x > hi.x) hi.x = marks[k].x;
    if (marks[k].y > hi.y) hi.y = marks[k].y;
  }
  th->size = (br_vec){hi.x - lo.x, hi.y - lo.y};
  th->start = (br_vec){t.start.x - lo.x, t.start.y - lo.y};
  th->finish = (br_vec){t.finish.x - lo.x, t.finish.y - lo.y};

  /* Chained segments are merged until a piece is about 1/500 of the track's width long. */
  const float big = th->size.x > th->size.y ? th->size.x : th->size.y;
  const float min_len = big / 500.f;
  th->lines = (br_vec *)malloc(sizeof(br_vec) * 2u * (size_t)(t.seg_count > 0 ? t.seg_count : 1));
  th->line_count = 0;
  if (th->lines) {
    br_vec from = {0}, to = {0};
    bool have = false;
    for (int32_t i = 0; i < t.seg_count; ++i) {
      const br_vec a = {t.segs[i].a.x - lo.x, t.segs[i].a.y - lo.y}, b = {t.segs[i].b.x - lo.x, t.segs[i].b.y - lo.y};
      if (have && a.x == to.x && a.y == to.y) {
        const float dx = to.x - from.x, dy = to.y - from.y;
        if (dx * dx + dy * dy < min_len * min_len) {
          to = b; /* still too short: extend it */
          continue;
        }
        th->lines[th->line_count * 2] = from;
        th->lines[th->line_count * 2 + 1] = to;
        th->line_count++;
        from = to;
        to = b;
        continue;
      }
      if (have) {
        th->lines[th->line_count * 2] = from;
        th->lines[th->line_count * 2 + 1] = to;
        th->line_count++;
      }
      from = a;
      to = b;
      have = true;
    }
    if (have) {
      th->lines[th->line_count * 2] = from;
      th->lines[th->line_count * 2 + 1] = to;
      th->line_count++;
    }
  }
  br_track_free(&t);
  th->state = 1;
}

static ImU32 rgba(float r, float g, float b, float a) { return igGetColorU32_Vec4((ImVec4_c){r, g, b, a}); }

static void thumb_draw(ImDrawList *dl, const track_thumb *th, ImVec2_c lo, ImVec2_c hi, bool hovered, const char *label) {
  ImDrawList_AddRectFilled(dl, lo, hi, hovered ? rgba(0.20f, 0.24f, 0.30f, 1.f) : rgba(0.13f, 0.15f, 0.18f, 1.f), 4.f, 0);
  ImDrawList_AddRect(dl, lo, hi, hovered ? rgba(0.55f, 0.7f, 1.f, 1.f) : rgba(0.3f, 0.33f, 0.38f, 1.f), 4.f, 0, 1.f);
  ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + 6.f, lo.y + 4.f}, rgba(0.92f, 0.92f, 0.92f, 1.f), label, NULL);
  if (th->state != 1) {
    ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + 6.f, hi.y - 20.f}, rgba(0.5f, 0.5f, 0.5f, 1.f), th->state < 0 ? "unreadable" : "...", NULL);
    return;
  }
  /* fit the track below the label, keeping its shape, centred */
  const float pad = 6.f, top = 22.f;
  const float bw = (hi.x - lo.x) - 2.f * pad, bh = (hi.y - lo.y) - top - pad;
  const float sx = th->size.x > 0.f ? bw / th->size.x : 1.f, sy = th->size.y > 0.f ? bh / th->size.y : 1e9f;
  const float scale = sx < sy ? sx : sy;
  const float ox = lo.x + pad + (bw - th->size.x * scale) * 0.5f;
  const float oy = lo.y + top + (bh - th->size.y * scale) * 0.5f + th->size.y * scale; /* y up */
#define TP(v) ((ImVec2_c){ox + (v).x * scale, oy - (v).y * scale})
  ImDrawList_PushClipRect(dl, lo, hi, true);
  const ImU32 line = rgba(0.85f, 0.85f, 0.85f, 1.f);
  for (int i = 0; i < th->line_count; ++i) ImDrawList_AddLine(dl, TP(th->lines[i * 2]), TP(th->lines[i * 2 + 1]), line, 1.f);
  ImDrawList_AddCircleFilled(dl, TP(th->start), 3.f, rgba(0.45f, 0.65f, 1.f, 1.f), 8);
  ImDrawList_AddCircleFilled(dl, TP(th->finish), 3.f, rgba(0.3f, 0.9f, 0.4f, 1.f), 8);
  ImDrawList_PopClipRect(dl);
#undef TP
}

/* ---- track import from the user's APK (br_import.c), on a worker thread ------ */

enum { IMPORT_IDLE = 0, IMPORT_RUNNING, IMPORT_DONE, IMPORT_FAILED };

/* The worker writes state, progress and message while the UI reads them: the first two are atomic,
 * the message is copied under `message_lock`. Everything else is written by one side at a time (the
 * UI before the worker starts, the worker before it sets the final state). */
typedef struct import_job {
  atomic_int state;
  _Atomic float progress;
  atomic_flag message_lock;
  char message[64];
  char note[512]; /* the error, or a warning after a partial import */
  int tracks;
  char out_dir[1024];
  char *paths[16];
  int path_count;
  bool applied; /* the finished import's tracks have been read in */
  bool add_bikes; /* only adding bikes from another APK (any version) to the imported ones */
  int added;      /* bikes added by an add_bikes job */
} import_job;

static import_job g_import = {.message_lock = ATOMIC_FLAG_INIT};

static void import_message_lock(import_job *job) {
  while (atomic_flag_test_and_set_explicit(&job->message_lock, memory_order_acquire)) {
  }
}

static void import_message_unlock(import_job *job) { atomic_flag_clear_explicit(&job->message_lock, memory_order_release); }

static void import_progress(void *user, float fraction, const char *message) {
  import_job *job = (import_job *)user;
  import_message_lock(job);
  snprintf(job->message, sizeof(job->message), "%s", message ? message : "");
  import_message_unlock(job);
  job->progress = fraction;
}

static void import_run(import_job *job) {
  br_import_options opt = {.progress = import_progress, .user = job};
  if (job->add_bikes) {
    job->added = br_import_add_bikes((const char *const *)job->paths, job->path_count, job->out_dir, &opt, job->note, sizeof(job->note));
    job->progress = 1.f;
    job->state = job->added >= 0 ? IMPORT_DONE : IMPORT_FAILED;
    return;
  }
  job->tracks = br_import_apks((const char *const *)job->paths, job->path_count, job->out_dir, &opt, job->note, sizeof(job->note));
  job->progress = 1.f;
  job->state = job->tracks > 0 ? IMPORT_DONE : IMPORT_FAILED;
}

#ifdef _WIN32
static void __cdecl import_thread(void *arg) { import_run((import_job *)arg); }
#else
static void *import_thread(void *arg) {
  import_run((import_job *)arg);
  return NULL;
}
#endif

static bool has_apk_extension(const char *path) {
  const char *dot = strrchr(path, '.');
  if (!dot) return false;
  char ext[8] = "";
  for (int i = 0; i < 7 && dot[1 + i]; ++i) ext[i] = (char)((dot[1 + i] >= 'A' && dot[1 + i] <= 'Z') ? dot[1 + i] + 32 : dot[1 + i]);
  return strcmp(ext, "apk") == 0 || strcmp(ext, "apks") == 0 || strcmp(ext, "xapk") == 0;
}

/* Starts importing from these files (the APKs among them), unless an import is already running:
 * the whole game (tracks, art, bikes), or with `add_bikes` only the bikes that look new. */
static void import_begin(const ft_engine_api *engine, const char *const *paths, uint32_t count, bool add_bikes) {
  if (!engine || g_import.state == IMPORT_RUNNING) return;
  g_import.add_bikes = add_bikes;
  g_import.added = 0;
  for (int i = 0; i < g_import.path_count; ++i) free(g_import.paths[i]);
  g_import.path_count = 0;
  for (uint32_t i = 0; i < count && g_import.path_count < 16; ++i) {
    if (!paths[i] || !has_apk_extension(paths[i])) continue;
    const size_t n = strlen(paths[i]);
    char *copy = (char *)malloc(n + 1);
    if (!copy) break;
    memcpy(copy, paths[i], n + 1);
    g_import.paths[g_import.path_count++] = copy;
  }
  if (g_import.path_count == 0) {
    g_import.state = IMPORT_FAILED;
    snprintf(g_import.note, sizeof(g_import.note), "That is not an APK. Drop the Bike Race .apk (or a .apks / .xapk bundle).");
    return;
  }
  /* written where tracks/ and thumbnail.png are read from */
  note_data_dir(engine);
  snprintf(g_import.out_dir, sizeof(g_import.out_dir), "%s", g_data_dir);
  g_import.note[0] = '\0';
  import_message_lock(&g_import);
  g_import.message[0] = '\0';
  import_message_unlock(&g_import);
  g_import.progress = 0.f;
  g_import.tracks = 0;
  g_import.applied = false;
  g_import.state = IMPORT_RUNNING;
#ifdef _WIN32
  if (_beginthread(import_thread, 0, &g_import) == (uintptr_t)-1L) {
#else
  pthread_t thread;
  if (pthread_create(&thread, NULL, import_thread, &g_import) == 0) pthread_detach(thread);
  else {
#endif
    g_import.state = IMPORT_FAILED;
    snprintf(g_import.note, sizeof(g_import.note), "Could not start the import.");
  }
}

static void import_start(const ft_engine_api *engine, const char *const *paths, uint32_t count) { import_begin(engine, paths, count, false); }

static void import_dialog_done(void *user, const char *path) {
  const ft_engine_api *engine = (const ft_engine_api *)user;
  if (path && path[0]) import_start(engine, &path, 1);
}

static void add_bikes_dialog_done(void *user, const char *path) {
  const ft_engine_api *engine = (const ft_engine_api *)user;
  if (path && path[0]) import_begin(engine, &path, 1, true);
}

/* ---- removing everything imported --------------------------------------------- */

static void reset_track_cache(void);

static bool has_suffix(const char *s, const char *suffix) {
  const size_t a = strlen(s), b = strlen(suffix);
  return a >= b && strcmp(s + a - b, suffix) == 0;
}

/* Deletes the files in `dir` (not below it) that an import writes, then the folder if empty. */
static int clear_import_dir(const char *dir) {
  int removed = 0;
  char **names = NULL;
  int n = 0, cap = 0;
#define KEEP_NAME(s)                                                                  \
  do {                                                                                \
    if (n == cap) {                                                                   \
      char **grown = (char **)realloc(names, sizeof(char *) * (size_t)(cap ? cap * 2 : 256)); \
      if (!grown) break;                                                              \
      names = grown;                                                                  \
      cap = cap ? cap * 2 : 256;                                                      \
    }                                                                                 \
    if ((names[n] = strdup(s)) != NULL) ++n;                                          \
  } while (0)
#ifdef _WIN32
  char pattern[1200];
  snprintf(pattern, sizeof(pattern), "%s/*", dir);
  struct _finddata_t fd;
  intptr_t h = _findfirst(pattern, &fd);
  if (h != -1) {
    do {
      if (!(fd.attrib & _A_SUBDIR)) KEEP_NAME(fd.name);
    } while (_findnext(h, &fd) == 0);
    _findclose(h);
  }
#else
  DIR *d = opendir(dir);
  if (d) {
    for (struct dirent *e; (e = readdir(d)) != NULL;)
      if (e->d_name[0] != '.') KEEP_NAME(e->d_name);
    closedir(d);
  }
#endif
  for (int i = 0; i < n; ++i) {
    const char *f = names[i];
    if (!(has_suffix(f, ".brtrack") || has_suffix(f, ".brtrack.visual") || strcmp(f, "index.txt") == 0 || strcmp(f, "extra_index.txt") == 0 || has_suffix(f, ".webp") ||
          has_suffix(f, ".png")))
      continue; /* only what an import writes */
    char path[1400];
    snprintf(path, sizeof(path), "%s/%s", dir, f);
    if (remove(path) == 0) removed++;
  }
#undef KEEP_NAME
  for (int i = 0; i < n; ++i) free(names[i]);
  free(names);
#ifdef _WIN32
  _rmdir(dir);
#else
  rmdir(dir);
#endif
  return removed;
}

static char g_remove_note[160]; /* the result of the last removal */

/* Removes everything the imports wrote (tracks, bikes, art, thumbnail), back to the setup screen.
 * The module's own files (README.txt, shaders/) stay. */
static void remove_imported(const ft_engine_api *engine) {
  note_data_dir(engine);
  if (!g_data_dir[0]) return;
  char path[1200];
  snprintf(path, sizeof(path), "%s/tracks", g_data_dir);
  int removed = clear_import_dir(path);
  snprintf(path, sizeof(path), "%s/bike_assets", g_data_dir);
  removed += clear_import_dir(path);
  static const char *const files[] = {"bikes.txt", "thumbnail.png", "apk_version.txt"};
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
    snprintf(path, sizeof(path), "%s/%s", g_data_dir, files[i]);
    if (remove(path) == 0) removed++;
  }
  bike_sprites_destroy(engine);
  load_bikes(engine); /* no bikes.txt: the built-in table */
  load_apk_version(engine);
  reset_track_cache();
  g_import.state = IMPORT_IDLE;
  g_import.note[0] = '\0';
  snprintf(g_remove_note, sizeof(g_remove_note), "Removed the imported APKs (%d files).", removed);
}

/* The "Remove APKs" button and its confirmation. */
static void remove_apks_button(const ft_engine_api *engine) {
  if (igButton("Remove APKs", (ImVec2_c){0.f, 0.f})) igOpenPopup_Str("Remove imported APKs?", 0);
  if (igIsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    igSetTooltip("Remove everything imported: the game's tracks and art, and the bikes added from other APKs.");
  if (igBeginPopupModal("Remove imported APKs?", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
    igTextUnformatted("This removes the imported tracks, art and bikes, the game's and every", NULL);
    igTextUnformatted("added APK's. Your projects are not touched. Import the game's APK again to", NULL);
    igTextUnformatted("get them back.", NULL);
    igSpacing();
    if (igButton("Remove", (ImVec2_c){120.f, 0.f})) {
      remove_imported(engine);
      igCloseCurrentPopup();
    }
    igSameLine(0.f, 8.f);
    if (igButton("Cancel", (ImVec2_c){120.f, 0.f})) igCloseCurrentPopup();
    igEndPopup();
  }
}

static void reset_track_cache(void) {
  g_index_count = -1;
  g_pack_open = -1;
  for (int i = 0; i < BR_MAX_LEVELS; ++i) {
    free(g_thumbs[i].lines);
    memset(&g_thumbs[i], 0, sizeof(g_thumbs[i]));
  }
}

/* The first frame after an import finishes, on whichever screen is up (the menu can start one while
 * a level is open): its bikes, art and tracks are read in. With a level open the simulation is redone,
 * since a reimport can take away bikes the tracks ride. */
static void import_apply(const ft_engine_api *engine, bool level_open) {
  if (g_import.state != IMPORT_DONE || g_import.applied) return;
  bike_sprites_destroy(engine); /* newly imported art is picked up too */
  if (g_import.add_bikes) {
    load_bikes(engine);
  } else {
    reset_track_cache();
    load_index(engine); /* the new tracks, and bikes.txt with them */
  }
  g_import.applied = true;
  if (level_open && engine->invalidate_simulation) engine->invalidate_simulation(0);
}

/* Called every frame the start screen is up: takes dropped APKs and finishes a completed import. */
static void import_poll(const ft_engine_api *engine) {
  if (engine->dropped_files) {
    const char *const *paths = NULL;
    const uint32_t count = engine->dropped_files(&paths);
    if (count && paths) import_start(engine, paths, count);
  }
  import_apply(engine, false);
}

static const ImVec4_c kErrorColor = {1.0f, 0.45f, 0.4f, 1.0f};

static void import_status(void);

static void import_status(void) {
  const int state = g_import.state;
  if (state == IMPORT_RUNNING) {
    char overlay[96];
    import_message_lock(&g_import);
    snprintf(overlay, sizeof(overlay), "%s", g_import.message[0] ? g_import.message : "Starting");
    import_message_unlock(&g_import);
    igProgressBar(g_import.progress, (ImVec2_c){-1.f, 0.f}, overlay);
  } else if (state == IMPORT_FAILED) {
    igPushTextWrapPos(0.f);
    igTextColored(kErrorColor, "%s", g_import.note[0] ? g_import.note : "The import failed.");
    igPopTextWrapPos();
  } else if (state == IMPORT_DONE && g_import.add_bikes) {
    if (g_import.added > 0)
      igText("Added %d bike%s from the APK (at the end of the bike list).", g_import.added, g_import.added == 1 ? "" : "s");
    if (g_import.note[0])
      igText("%s", g_import.note);
    else if (g_import.added <= 0)
      igText("No new bikes: every bike in that APK matches one you already have.");
  } else if (state == IMPORT_DONE) {
    igText("Imported %d tracks.", g_import.tracks);
    if (g_import.note[0]) {
      igPushTextWrapPos(0.f);
      igTextDisabled("%s", g_import.note);
      igPopTextWrapPos();
    }
  }
}

/* The first-run panel: everything the module needs comes from the user's own APK. */
static void setup_panel(const ft_engine_api *engine) {
  igPushFont(NULL, 18.f);
  igTextUnformatted("Set up Bike Race", NULL);
  igPopFont();
  igTextWrapped("Drop your Bike Race APK onto this window. FrameTee reads the levels and the icon from your own "
                "copy of the game; nothing is downloaded and nothing is changed on your phone.");
  igSpacing();
  igPushTextWrapPos(0.f);
  igTextColored((ImVec4_c){1.0f, 0.82f, 0.35f, 1.0f},
                "The first import must be the unmodded game, Bike Race 8.32.0 to " BR_NEWEST_VERSION ". Other versions and mods do not work here.");
  igTextDisabled("Once it is imported, use \"Add bikes from APK...\" on the start screen for bikes from any version or mod.");
  igPopTextWrapPos();
  igSpacing();

  /* the drop zone */
  ImDrawList *dl = igGetWindowDrawList();
  const ImVec2_c lo = igGetCursorScreenPos();
  const float width = igGetContentRegionAvail().x, height = 110.f;
  const ImVec2_c hi = {lo.x + width, lo.y + height};
  const bool busy = g_import.state == IMPORT_RUNNING;
  ImDrawList_AddRectFilled(dl, lo, hi, rgba(0.13f, 0.15f, 0.18f, 1.f), 6.f, 0);
  ImDrawList_AddRect(dl, lo, hi, busy ? rgba(0.55f, 0.7f, 1.f, 1.f) : rgba(0.45f, 0.48f, 0.55f, 1.f), 6.f, 0, 1.5f);
  const char *title = busy ? "Reading the game's levels..." : "Drop the Bike Race APK here (8.32.0 to " BR_NEWEST_VERSION ")";
  const char *sub = busy ? "" : "base.apk, or a .apks / .xapk bundle";
  const ImVec2_c ts = igCalcTextSize(title, NULL, false, -1.f), ss = igCalcTextSize(sub, NULL, false, -1.f);
  ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + (width - ts.x) * 0.5f, lo.y + height * 0.5f - ts.y}, rgba(0.92f, 0.92f, 0.92f, 1.f), title, NULL);
  ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + (width - ss.x) * 0.5f, lo.y + height * 0.5f + 4.f}, rgba(0.6f, 0.6f, 0.6f, 1.f), sub, NULL);
  igDummy((ImVec2_c){width, height});
  igSpacing();

  if (busy) igBeginDisabled(true);
  if (igButton("Choose APK...", (ImVec2_c){0.f, 0.f}) && engine->open_file_dialog)
    engine->open_file_dialog("Bike Race APK (8.32.0 to " BR_NEWEST_VERSION ")", "apk,apks,xapk", import_dialog_done, (void *)engine);
  if (busy) igEndDisabled();
  igSpacing();
  import_status();
  if (g_remove_note[0] && g_import.state == IMPORT_IDLE) igTextDisabled("%s", g_remove_note);

  igSpacing();
  if (igCollapsingHeader_TreeNodeFlags("Getting the APK from your phone", 0)) {
    igBulletText("Easiest: an \"APK extractor\" or file manager app that can share installed apps. Share Bike Race to "
                 "your computer and drop the file here.");
    igBulletText("With USB debugging on:");
    igIndent(0.f);
    igTextDisabled("adb shell pm path com.topfreegames.bikeracefreeworld");
    igTextDisabled("adb pull <the base.apk path it prints>");
    igUnindent(0.f);
    igBulletText("Split installs (several APKs) work too: drop them together, or just base.apk.");
  }
}

/* The game's names for its worlds (its Shop_Item_World<N>_Name strings), by world number. World 27
 * "Dunes 3" is from Bike Race Plus 10.2 (tools/plus_world.py extracts it; listed in tracks/extra_index.txt). */
static const char *world_name(int world) {
  static const char *const names[] = {
      "Desert",   "Arctic",       "Dunes",      "Hills",     "Beach",     "Savanna",     "Desert 2",
      "Arctic 2", "Dunes 2",      "Hills 2",    "Beach 2",   "Savanna 2", "Holiday",     "Holiday 2",
      "Special",  "Halloween",    "Thanksgiving", "Holiday 3", "Easter",  "Holiday 4",   "Bike Bowl",
      "4th of July", "Christmas", "Desert 3",   "Arctic 3",  "Thanksgiving 2", "Dunes 3"};
  /* The iOS game's two challenge worlds (Bike Race Pro 7.15.2, its rainbow_world_name and
   * moon_gravity_world_name), by its own world numbers; tools/ios_worlds.py extracts them. */
  if (world == 1000) return "Rainbow Speed";
  if (world == 1001) return "Moon Gravity";
  return world >= 1 && world <= (int)(sizeof(names) / sizeof(names[0])) ? names[world - 1] : NULL;
}

static void splash_tracks(const ft_engine_api *engine);

/* Names a multiplayer run's level and bike, and finds them among the imported ones. */
static bool replay_describe(br_replay_target *t, char *level_id, size_t size) {
  static char level_name[96], bike_name[96];
  const char *world = world_name(t->world);
  if (world) snprintf(level_name, sizeof(level_name), "%s - Level %d", world, t->level);
  else snprintf(level_name, sizeof(level_name), "World %d - Level %d", t->world, t->level);
  const int32_t bike = bike_vanilla_index(t->bike);
  if (bike >= 0) snprintf(bike_name, sizeof(bike_name), "%s", br_bike_get(bike)->name);
  else snprintf(bike_name, sizeof(bike_name), "Bike %d", t->bike);
  t->level_name = level_name;
  t->bike_name = bike_name;
  t->bike_code = bike >= 0 ? bike_code(bike) : 0;
  snprintf(level_id, size, BR_ID_PREFIX "w%d_l%d", t->world, t->level - 1);
  bool there = false;
  for (int i = 0; i < g_index_count && !there; ++i) there = g_index[i].world == t->world && g_index[i].level == t->level - 1;
  return there && bike >= 0;
}

static void splash(const ft_engine_api *engine, void **context, const ft_ui_frame *frame) {
  (void)context;
  if (!engine || !frame) return;
  import_poll(engine);
  load_index(engine);

  igPushFont(NULL, 22.f);
  igTextUnformatted("Bike Race", NULL);
  igPopFont();
  igTextDisabled("Pick a track. Inputs: throttle, brake and tilt angle, 60 ticks per second.");
  igSpacing();
  igSeparator();
  igSpacing();

  if (g_index_count <= 0 || (g_import.state == IMPORT_RUNNING && !g_import.add_bikes)) {
    setup_panel(engine);
    return;
  }
  /* Keep reimport available after setup, so users can refresh tracks and art without
   * removing the working copy first. */
  const bool import_busy = g_import.state == IMPORT_RUNNING;
  if (import_busy) igBeginDisabled(true);
  if (igButton("Import tracks from APK...", (ImVec2_c){0.f, 0.f}) && engine->open_file_dialog)
    engine->open_file_dialog("Bike Race APK (8.32.0 to " BR_NEWEST_VERSION ")", "apk,apks,xapk", import_dialog_done, (void *)engine);
  if (igIsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    igSetTooltip("Refresh tracks, art and bikes from Bike Race 8.32.0 to " BR_NEWEST_VERSION ". This also removes the bikes added\n"
                 "from other APKs; add them again afterwards if you want them.");
  igSameLine(0.f, 8.f);
  if (igButton("Add bikes from APK...", (ImVec2_c){0.f, 0.f}) && engine->open_file_dialog)
    engine->open_file_dialog("Bike Race APK (any version or mod)", "apk,apks,xapk", add_bikes_dialog_done, (void *)engine);
  if (igIsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    igSetTooltip("Any version of the game or a mod: its bikes that differ from yours (stats or art) are added to the end of\n"
                 "the bike list. Nothing is replaced, so bike numbers you already use stay the same.");
  igSameLine(0.f, 8.f);
  remove_apks_button(engine);
  if (import_busy) igEndDisabled();
  igSameLine(0.f, 12.f);
  igTextDisabled("%d bikes (%s).", br_bike_count(), br_bikes_imported() ? "from your APKs" : "built-in table");
  if (igIsItemHovered(0))
    igSetTooltip("Bike Race %s: tilt is %s.\nOnly TASes made with this version open.", g_apk_version[0] ? g_apk_version : g_apk_rounds_tilt ? "8.33.0 or newer" : "before 8.33.0",
                 g_apk_rounds_tilt ? "rounded to 1/4096, as the game does since 8.33.0" : "not rounded, as in the game before 8.33.0");
  if (g_import.state != IMPORT_IDLE) import_status();
  igSpacing();

  if (igButton("Open blank level", (ImVec2_c){0.f, 0.f})) {
    br_replay_forget();
    engine->request_level(BR_BLANK_ID);
  }
  if (igIsItemHovered(0)) igSetTooltip("A long flat floor and nothing else, the bike starting on it.");
  igSameLine(0.f, 8.f);
  static bool searching;
  if (igButton("Search maps with MP link", (ImVec2_c){0.f, 0.f})) searching = true;
  if (igIsItemHovered(0)) igSetTooltip("The maps and bikes a player has multiplayer replays of.");
  igSpacing();
  if (searching) {
    searching = br_replay_maps(engine, replay_describe, g_level_opens);
    return;
  }

  /* The game's own tracks, and user created levels (UCLs) from a level server. */
  if (igBeginTabBar("br_start_tabs", 0)) {
    if (igBeginTabItem("Tracks", NULL, 0)) {
      splash_tracks(engine);
      igEndTabItem();
    }
    if (igBeginTabItem("UCLs", NULL, 0)) {
      br_ucl_browser(engine);
      igEndTabItem();
    }
    igEndTabBar();
  }
}

static void pack_title(int world, char *out, size_t size) {
  const char *name = world_name(world);
  if (name) snprintf(out, size, "%s (World %d)", name, world);
  else snprintf(out, size, "World %d", world);
}

/* A pack's box in lo..hi: its picture with its name along the bottom or, without one (the iOS worlds, or
 * an import from before the cards were taken), the first level's drawing under its name. */
static void pack_draw(ImDrawList *dl, int world, int first, ImVec2_c lo, ImVec2_c hi, bool hovered) {
  char title[64];
  const char *name = world_name(world);
  if (name) snprintf(title, sizeof(title), "%s", name);
  else pack_title(world, title, sizeof(title));
  const pack_picture *picture = pack_picture_for(world);
  if (!picture || picture->state != 1) {
    thumb_draw(dl, &g_thumbs[first], lo, hi, hovered, title);
    return;
  }
  /* the photo alone, straightened: the tilted part of the card's texture fills the box */
  const float x0 = picture->x, x1 = x0 + picture->w, y0 = picture->y;
  const float y1 = y0 + picture->w * PACK_PHOTO_SHAPE * (hi.y - lo.y) / (hi.x - lo.x);
#define PHOTO(u, v) ((ImVec2_c){kPhotoTL.x + (kPhotoTR.x - kPhotoTL.x) * (u) + (kPhotoBL.x - kPhotoTL.x) * (v), \
                                kPhotoTL.y + (kPhotoTR.y - kPhotoTL.y) * (u) + (kPhotoBL.y - kPhotoTL.y) * (v)})
  const ImTextureRef_c ref = {._TexData = NULL, ._TexID = (ImTextureID)picture->texture_id};
  ImDrawList_AddImageQuad(dl, ref, lo, (ImVec2_c){hi.x, lo.y}, hi, (ImVec2_c){lo.x, hi.y}, PHOTO(x0, y0), PHOTO(x1, y0), PHOTO(x1, y1),
                          PHOTO(x0, y1), 0xFFFFFFFFu);
#undef PHOTO
  ImDrawList_AddRectFilled(dl, (ImVec2_c){lo.x, hi.y - 22.f}, hi, rgba(0.f, 0.f, 0.f, .6f), 0.f, 0);
  ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + 6.f, hi.y - 19.f}, 0xFFFFFFFFu, title, NULL);
  ImDrawList_AddRect(dl, lo, hi, hovered ? 0xFFFFFFFFu : rgba(0.3f, 0.33f, 0.38f, 1.f), 0.f, 0, hovered ? 2.f : 1.f);
}

/* The level packs, a box each; a click shows the pack's levels. */
static void splash_packs(const ft_engine_api *engine) {
  if (!igBeginChild_Str("br_pack_list", (ImVec2_c){0.f, 0.f}, 0, 0)) {
    igEndChild();
    return;
  }
  const float box_w = 184.f, box_h = 104.f, gap = 8.f; /* three to a row */
  int loads_left = 4; /* pictures read per frame, so the screen never stalls */
  for (int i = 0, next; i < g_index_count; i = next) {
    const int world = g_index[i].world;
    for (next = i + 1; next < g_index_count && g_index[next].world == world;) ++next;
    pack_picture *picture = pack_picture_for(world);
    if (picture && picture->state == 0 && loads_left > 0) {
      pack_picture_load(engine, picture);
      --loads_left;
    }
    if ((!picture || picture->state < 0) && g_thumbs[i].state == 0 && loads_left > 0) {
      thumb_load(engine, i);
      --loads_left;
    }
    igPushID_Int(world);
    if (igInvisibleButton("pack", (ImVec2_c){box_w, box_h}, 0)) g_pack_open = world;
    const bool hovered = igIsItemHovered(0);
    pack_draw(igGetWindowDrawList(), world, i, igGetItemRectMin(), igGetItemRectMax(), hovered);
    if (hovered) {
      char title[64];
      pack_title(world, title, sizeof(title));
      igSetTooltip("%s\n%d level%s", title, next - i, next - i == 1 ? "" : "s");
    }
    igPopID();
    if (next < g_index_count) {
      igSameLine(0.f, gap);
      if (igGetContentRegionAvail().x < box_w) igNewLine();
    }
  }
  igEndChild();
}

/* The imported tracks: the level packs, then the picked pack's levels as a grid of thumbnails. */
static void splash_tracks(const ft_engine_api *engine) {
  const int world = g_pack_open;
  if (world < 0) {
    splash_packs(engine);
    return;
  }
  if (igButton("< Level packs", (ImVec2_c){0.f, 0.f})) g_pack_open = -1;
  igSameLine(0.f, 12.f);
  char title[64];
  pack_title(world, title, sizeof(title));
  igAlignTextToFramePadding();
  igTextUnformatted(title, NULL);

  /* The start screen's panel does not scroll, so the track grid gets its own scrolling
   * region filling the rest of it (mouse wheel and scrollbar), one per pack. */
  char list_id[32];
  snprintf(list_id, sizeof(list_id), "br_track_list%d", world);
  if (!igBeginChild_Str(list_id, (ImVec2_c){0.f, 0.f}, 0, 0)) {
    igEndChild();
    return;
  }
  const float thumb_w = 200.f, thumb_h = 84.f, gap = 8.f;
  int loads_left = 4; /* thumbnails read per frame, so opening a pack never stalls */
  for (int i = 0; i < g_index_count; ++i) {
    const index_entry *e = &g_index[i];
    if (e->world != world) continue;
    if (g_thumbs[i].state == 0 && loads_left > 0) {
      thumb_load(engine, i);
      --loads_left;
    }
    igPushID_Int(i);
    if (igInvisibleButton("track", (ImVec2_c){thumb_w, thumb_h}, 0)) {
      char stem[48];
      snprintf(stem, sizeof(stem), "%s", e->file);
      char *dot = strrchr(stem, '.');
      if (dot) *dot = '\0';
      char id[64];
      snprintf(id, sizeof(id), BR_ID_PREFIX "%s", stem);
      br_replay_forget();
      engine->request_level(id);
    }
    const bool hovered = igIsItemHovered(0);
    const ImVec2_c lo = igGetItemRectMin(), hi = igGetItemRectMax();
    char label[24];
    snprintf(label, sizeof(label), "Level %d", e->level + 1);
    thumb_draw(igGetWindowDrawList(), &g_thumbs[i], lo, hi, hovered, label);
    if (hovered) {
      const char *name = world_name(e->world);
      igSetTooltip("%s%sWorld %d - Level %d (%d segments)", name ? name : "", name ? " - " : "", e->world, e->level + 1, e->segs);
    }
    igPopID();
    const bool last_in_world = i + 1 >= g_index_count || g_index[i + 1].world != world;
    if (!last_in_world) {
      igSameLine(0.f, gap);
      /* wrap when the next button would not fit */
      if (igGetContentRegionAvail().x < thumb_w) igNewLine();
    }
  }
  igEndChild();
}

/* The Replay window looks for the open level and the selected track's bike. */
static void replay_ui(ft_game *game, const ft_ui_frame *frame) {
  if (!game->current_level) return;
  const int32_t bike = track_bike(game, frame->state.selected_player >= 0 ? frame->state.selected_player : 0);
  const ft_level *level = game->current_level;
  br_replay_ui(game->engine, &(br_replay_target){.world = level->world,
                                                 .level = level->level + 1,
                                                 .bike = bike_is_custom(bike) || bike_is_modded(bike) ? -1 : br_bike_get(bike)->game_type % BR_IOS_TYPE,
                                                 .bike_code = bike_code(bike),
                                                 .level_name = level->name,
                                                 .bike_name = br_bike_get(bike)->name},
               g_level_opens);
}

static void ui(ft_game *game, const ft_ui_frame *frame) {
  if (!game || !frame) return;
  if (frame->slot == FT_UI_PANELS) {
    import_apply(game->engine, true); /* an import still running when a level was opened */
    ability_lane_update(game, frame);
    player_panel(game, frame);
    bike_mismatch_ui(game);
    replay_ui(game, frame);
    return;
  }
  if (frame->slot != FT_UI_MAIN_MENU) return;
  if (!igBeginMenu("Bike Race", true)) return;
  if (igMenuItem_Bool("Open blank level", NULL, false, game->engine->request_level != NULL)) game->engine->request_level(BR_BLANK_ID);
  igEndMenu();
}

/* ---- module ------------------------------------------------------------------ */

static const ft_panel_desc kPanels[] = {{BR_PANEL_PLAYER, FT_DOCK_RIGHT}};

/* ---- project file names ------------------------------------------------------------- */

/* A world's group name for sorting: worlds that share a name are numbered from 1 ("Desert 1",
 * "Desert 2", "Desert 3"); a world whose name is not shared keeps it ("Halloween"). */
static void world_group_name(int world, char *out, size_t size) {
  const char *name = world_name(world);
  if (!name) {
    snprintf(out, size, "World %d", world);
    return;
  }
  const size_t len = strlen(name);
  if (len > 2 && name[len - 2] == ' ' && name[len - 1] >= '0' && name[len - 1] <= '9') {
    snprintf(out, size, "%s", name);
    return;
  }
  for (int w = 1; world_name(w); ++w) {
    const char *other = world_name(w);
    if (w != world && strncmp(other, name, len) == 0 && other[len] == ' ') {
      snprintf(out, size, "%s 1", name);
      return;
    }
  }
  snprintf(out, size, "%s", name);
}

/* "<map> - <time> - <bike>" for the run on the first track, e.g. "Desert 1 1 - 6.850s - Regular Bike"
 * or "UCL zt4c0h - 5.567s - Ultra Bike", so saved projects sort by map, then time. A UCL is named by
 * its share code when that is known (see br_ucl_code), otherwise by its title or id. The time is the
 * game's (see game_time_ticks), wherever on the track the bike crosses the line, coasting over it
 * after the last input included; a run that does not finish says "unfinished". */
static bool project_file_name(ft_game *game, char *out, size_t out_size) {
  if (!game || !game->engine || !game->current_level || !out || out_size == 0) return false;
  const ft_level *L = game->current_level;

  char map[96];
  const char *ucl = strncmp(L->id, BR_ID_PREFIX BR_UCL_ID_PREFIX, strlen(BR_ID_PREFIX BR_UCL_ID_PREFIX)) == 0
                        ? L->id + strlen(BR_ID_PREFIX BR_UCL_ID_PREFIX)
                        : NULL;
  if (ucl) {
    const char *code = br_ucl_code(ucl);
    const char *title = br_ucl_title(ucl);
    snprintf(map, sizeof(map), "UCL %.80s", code ? code : title ? title : ucl);
  } else if (L->world >= 1) {
    char group[64];
    world_group_name(L->world, group, sizeof(group));
    snprintf(map, sizeof(map), "%s %d", group, L->level + 1);
  } else {
    snprintf(map, sizeof(map), "%s", L->name);
  }

  char time[32] = "unfinished";
  const int32_t finish = track_finish_tick(game, 0);
  if (finish >= 0) snprintf(time, sizeof(time), "%.3fs", game_time_ticks(finish) / (double)BR_TICKS_PER_SECOND);

  const br_bike_params *bike = br_bike_get(track_bike(game, 0));
  char name[256];
  snprintf(name, sizeof(name), "%s - %s - %s", map, time, bike && bike->name ? bike->name : "Regular Bike");
  /* characters Windows does not allow in file names */
  size_t n = 0;
  for (const char *c = name; *c && n + 4 < out_size; ++c) {
    if (*c == '?') {
      memcpy(out + n, "\xEF\xBC\x9F", 3); /* the full-width question mark looks the same */
      n += 3;
    } else {
      out[n++] = strchr("<>:\"/\\|*", *c) ? '_' : *c;
    }
  }
  out[n] = '\0';
  return n > 0;
}

/* The custom bikes, for plugins that run their own copy of br_sim (the bruteforce plugin): slot k is
 * bike number BR_CUSTOM_INDEX + k, slot 0 the phase test bike, 1-3 the offline Magnet, Monster and Plane. */
FT_GAME_EXPORT int32_t br_edit_custom_count(void) { return br_custom_count(); }
FT_GAME_EXPORT const br_bike_params *br_edit_custom_get(int32_t k) { return br_custom_get(k); }
/* Whether the project rounds the tilt (8.33.0 and newer), for plugins with their own copy of br_sim. */
FT_GAME_EXPORT bool br_edit_tilt_rounding(void) { return br_tilt_rounding(); }
/* The project's ghost hanging fix setting, for plugins with their own copy of br_sim. */
FT_GAME_EXPORT bool br_edit_hanging_fix(void) { return br_hanging_fix(); }

/* What the game's ghost recorder (m1/f.s, Ca/d.f; tools/brghost) takes from a world, in game units: the
 * rider point and the wheelbase angle (float differences, atan2 in double back to float, radians), plus the
 * bike's id and name. For frametee --ghost-out; false without a world. */
FT_GAME_EXPORT bool br_edit_ghost_pose(const ft_world *w, float out[3], const char **bike_id, const char **bike_name) {
  if (!w || !out) return false;
  const br_vec r = w->bike.m[BR_RIDER].pos, fr = w->bike.m[BR_FRONT].pos, re = w->bike.m[BR_REAR].pos;
  const float dy = fr.y - re.y, dx = fr.x - re.x;
  out[0] = r.x;
  out[1] = r.y;
  out[2] = (float)atan2((double)dy, (double)dx);
  const br_bike_params *bike = br_bike_get(w->bike.bike_index);
  if (bike_id) *bike_id = bike ? bike->id : "";
  if (bike_name) *bike_name = bike ? bike->name : "";
  return true;
}

/* ---- live track edits (plugins/bikerace_track_editor) ------------------------------------------- */

/* Replaces `level`'s track with `bytes` (the .brtrack layout) in place: the physics, the drawing and
 * what a project saves all take the new track, and the engine re-simulates from tick 0. `level` is the
 * one the timeline's worlds run on (the plugin reads it from a world): game->current_level is only the
 * level opened last, which need not be it. The view origin stays put so nothing on screen jumps.
 * `initial` (may be NULL) is the active group's starting world: when the start moved, its bike and
 * camera move with it, keeping the chosen bike. The plugin finds this by name in the loaded module;
 * false without a level or when the bytes are not a track. */
FT_GAME_EXPORT bool br_edit_set_level_track(ft_level *level, const void *bytes, size_t size, ft_world *initial) {
  ft_game *game = g_edit_game;
  if (!game || !level || !bytes) return false;
  ft_level *L = level;
  br_track t;
  if (!br_track_load(&t, (const uint8_t *)bytes, size)) return false;
  uint8_t *raw = (uint8_t *)malloc(size);
  if (!raw) {
    br_track_free(&t);
    return false;
  }
  memcpy(raw, bytes, size);
  br_track_prepare(&t);
  const br_vec moved = {t.start.x - L->track.start.x, t.start.y - L->track.start.y};

  br_track_free(&L->track);
  L->track = t;
  free(L->raw);
  L->raw = raw;
  L->raw_size = size;

  br_track_visual *old = L->track_visual;
  const int32_t old_count = L->track_visual_count;
  L->track_visual = NULL;
  L->track_visual_count = 0;
  level_visual_compute(L);
  level_visual_keep(L, old, old_count);
  free(old);

  const ft_engine_api *api = game->engine;
  mesh_retire(L->track_surface_mesh);
  mesh_retire(L->track_backdrop_mesh);
  mesh_retire(L->track_post_mesh);
  mesh_retire(L->track_classic_mesh);
  L->track_surface_mesh = L->track_backdrop_mesh = L->track_post_mesh = L->track_classic_mesh = NULL;
  L->track_mesh_ready = L->track_classic_ready = L->track_mesh_failed = false;

  /* the level's bounds only grow, measured from the fixed origin */
  const float w = t.max.x - L->origin.x + BR_MARGIN_X, h = L->origin.y - fminf(t.min.y, t.start.y) + BR_MARGIN_Y;
  if (w > L->view_w) L->view_w = w;
  if (h > L->view_h) L->view_h = h;

  if (initial && initial->level == L && (moved.x != 0.f || moved.y != 0.f) && initial->tick == 0) {
    for (int i = 0; i < BR_MASS_COUNT; ++i) {
      initial->bike.m[i].pos.x += moved.x;
      initial->bike.m[i].pos.y += moved.y;
    }
    initial->cam.x += moved.x;
    initial->cam.y += moved.y;
  }
  if (api && api->invalidate_simulation) api->invalidate_simulation(0);
  if (api && api->mark_dirty) api->mark_dirty();
  return true;
}

/* The best time a run in the timeline finishes the level in, in seconds; 0 when none does. Not with the custom
 * bikes, which can get through what the game's cannot. */
FT_GAME_EXPORT float br_edit_best_time(void) {
  ft_game *game = g_edit_game;
  const ft_engine_api *api = game ? game->engine : NULL;
  if (!api || !api->timeline_world_count || !api->timeline_world_info || !api->timeline_player_track) return 0.f;
  int32_t best = -1;
  for (uint32_t wi = 0; wi < api->timeline_world_count(); ++wi) {
    ft_timeline_world_info info = {.struct_size = sizeof(info)};
    if (!api->timeline_world_info(wi, &info)) continue;
    for (uint32_t k = 0; k < info.player_count; ++k) {
      const int32_t track = api->timeline_player_track(wi, k);
      if (track < 0 || bike_is_custom(track_bike(game, track))) continue;
      const int32_t finish = track_finish_tick(game, track);
      if (finish > 1 && (best < 0 || finish < best)) best = finish;
    }
  }
  return best < 0 ? 0.f : (float)(game_time_ticks(best) / (double)BR_TICKS_PER_SECOND);
}

/* The share code this project's level is uploaded under, "" when it is not yet. */
FT_GAME_EXPORT const char *br_edit_uploaded_code(void) { return g_uploaded_code; }

/* Uploads `level` as it is now with `best` as its best time, which the stars go by (gold is within 3% of it),
 * in the layout breaddev's level editor writes. */
FT_GAME_EXPORT bool br_edit_upload(const ft_level *level, float best, bool overwrite) {
  if (!g_edit_game || !level || !(best > 0.f) || level->track.seg_count <= 0 || (overwrite && !g_uploaded_code[0])) return false;
  const br_track *t = &level->track;
  byte_writer w = {0};
  w.cap = 40 + (size_t)t->seg_count * 16;
  w.out = (uint8_t *)malloc(w.cap);
  if (!w.out) return false;
  const float head[10] = {36.f, 0.f, best, best * 1.6f, best * 1.3f, best * 1.03f, t->start.x, t->start.y, t->finish.x, t->finish.y};
  for (int32_t i = 0; i < 10 + t->seg_count * 4; ++i) {
    uint32_t v = 5; /* the layout's version, a whole number */
    const float f = i < 10 ? head[i] : ((const float *)&t->segs[(i - 10) / 4])[(i - 10) % 4];
    if (i != 1) memcpy(&v, &f, 4);
    const uint8_t be[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    put(&w, be, 4);
  }
  const bool ok = br_ucl_upload(g_edit_game->engine, w.out, w.size, overwrite ? g_uploaded_code : NULL);
  free(w.out);
  return ok;
}

/* br_ucl_upload_poll, keeping the code of a level that arrived with the project. */
FT_GAME_EXPORT int br_edit_upload_poll(char *text, size_t size) {
  const int state = br_ucl_upload_poll(text, size);
  if (state == 2) {
    snprintf(g_uploaded_code, sizeof(g_uploaded_code), "%.7s", text);
    if (g_edit_game && g_edit_game->engine->mark_dirty) g_edit_game->engine->mark_dirty();
  }
  return state;
}

static const ft_game_module kModule = {
    .struct_size = sizeof(ft_game_module),
    .abi_version = FT_GAME_ABI_VERSION,
    .abi_revision = FT_GAME_ABI_REVISION,

    .info = {.struct_size = sizeof(ft_game_info),
             .id = "bikerace",
             .display_name = "Bike Race",
             .version = "0.2.0",
             .author = "spook",
             .url = NULL,
             .thumbnail = "thumbnail.png"}, /* made by the APK import (br_import.c) */

    .constraints = {.struct_size = sizeof(ft_game_constraints),
                    .caps = FT_CAP_WORLD_SERIALIZE | FT_CAP_LEVEL_FROM_MEMORY | FT_CAP_TIMELINE_EVENTS | FT_CAP_RENDERS_LEVEL | FT_CAP_HEADLESS |
                            FT_CAP_EXPORTERS | FT_CAP_HOSTS_STARTING_STATE | FT_CAP_SAVESTATES | FT_CAP_RECORDINGS,
                    .min_players = 1,
                    .max_players = 1,
                    .ticks_per_second = BR_TICKS_PER_SECOND,
                    .units_per_tile = 1.f,
                    .default_camera_height = 3.f, /* the game's at-rest framing: 2 * 1.5 units tall */
                    .variants = NULL,
                    .variant_count = 0,
                    .camera_modes = kCameraModes,
                    .camera_mode_count = CAM_COUNT,
                    .level_extension = "brtrack",
                    .level_filter_name = "Bike Race track",
                    .recording_extension = "brreplay",
                    .recording_filter_name = "Replay"},

    .input_schema = &kInputSchema,
    .entity_classes = kEntityClasses,
    .entity_class_count = CLASS_COUNT,

    .create = game_create,
    .destroy = game_destroy,
    .update = NULL,

    .level_load_path = level_load_path,
    .level_load_memory = level_load_memory,
    .level_destroy = level_destroy,
    .level_info = level_info,
    .level_serialize = level_serialize,

    .world_create = world_create,
    .world_destroy = world_destroy,
    .world_copy = world_copy,
    .world_step = world_step,
    .world_tick = world_tick,
    .world_player_count = world_player_count,
    .world_player_view = world_player_view,
    .world_add_player = NULL,
    .world_remove_player = NULL,
    .world_serialize = world_serialize,
    .world_deserialize = world_deserialize,

    .input_default = input_default,
    .input_get = input_get,
    .input_set = input_set,
    .input_get_vec2 = input_get_vec2,
    .input_set_vec2 = input_set_vec2,
    .input_describe = input_describe,

    .entity_prop_get = entity_prop_get,
    .entity_prop_set = entity_prop_set,
    .entity_count = entity_count,
    .entity_trail = entity_trail,

    .render = render,
    .resources_create = NULL,
    .resources_destroy = NULL,

    .ui = ui,
    .panels = kPanels,
    .panel_count = 1,
    .collect_events = collect_events,
    .project_file_name = project_file_name,

    .recording_open = recording_open,
    .recording_destroy = recording_destroy,
    .recording_info = recording_info,
    .recording_player = recording_player,
    .recording_level_matches = recording_level_matches,
    .recording_tick_flags = recording_tick_flags,
    .recording_input = recording_input,
    .world_step_playback = world_step_playback,
    .world_place_playback = world_place_playback,
    .recording_request = recording_request,

    .exporter_count = exporter_count,
    .exporter_desc = exporter_desc,
    .export_run = export_run,

    .status_lines = status_lines,
    .player_label = player_label,
    .camera_update = camera_update,

    .setting_count = setting_count,
    .setting_desc = setting_desc,
    .setting_get = setting_get,
    .setting_set = setting_set,

    .project_save = project_save,
    .project_load = project_load,
    .input_get_float = input_get_float,
    .input_set_float = input_set_float,
    .linked_actions = NULL,
    .linked_action_count = 0,
    .linked_input_update = NULL,
    .splash = splash,
};

FT_GAME_EXPORT const ft_game_module *ft_game_module_entry(uint32_t engine_abi_version) {
  if (engine_abi_version != FT_GAME_ABI_VERSION) return NULL;
  return &kModule;
}
