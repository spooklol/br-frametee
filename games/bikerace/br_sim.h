/* Bike Race physics simulation for FrameTee.
 *
 * An independent implementation of the game's mass-spring bike model, written
 * from a behavioural description (see README.md in this directory). It holds no
 * game code or data: tracks are loaded at runtime from files the user generates
 * from their own installed copy of the game.
 *
 * All arithmetic is IEEE single precision unless noted, in the same operation
 * order the behaviour description specifies. Build with -ffp-contract=off and
 * without fast-math so results stay bit-identical.
 */
#ifndef BR_SIM_H
#define BR_SIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct br_vec {
  float x, y;
} br_vec;

typedef struct br_seg {
  br_vec a, b;
} br_seg;

/* A loaded track: segments plus the x-bucketed broad phase built from them. */
typedef struct br_track {
  br_seg *segs;
  int32_t seg_count;
  float values[3]; /* per-level values from the file header (medal times, unverified) */
  br_vec start;
  br_vec finish;

  float *bounds;       /* bucket boundaries, bound_count entries (+1 zeroed slot) */
  int32_t bound_count;
  int32_t *bucket_off; /* bucket i holds bucket_idx[bucket_off[i] .. bucket_off[i+1]) */
  int32_t *bucket_idx;
  int32_t bucket_count;

  br_vec min, max; /* extent of all segment endpoints */

  struct br_quick *quick; /* what br_track_prepare readied for faster stepping, or NULL */
} br_track;

/* Constants the game hard-codes for every bike. Only a bike with `tuned` set reads its own copy; every
 * other bike uses the game's values (br_bike_tuning_default), so its physics stay exactly the game's. */
typedef struct br_bike_tuning {
  float rider_mass, front_mass, rear_mass; /* 1, 1, 1 */
  float frame_stiffness, frame_damping;    /* rider-wheel and wheelbase springs: 1600, 40 */
  float ground_stiffness, ground_damping;  /* wheel-ground spring: 4900, 112 */
  float wheel_radius;                      /* contact distance and ground spring rest: 0.1 */
  float rider_height;                      /* rider point above the axles: 0.32 */
  float crash_radius;                      /* rider point vs the track: 0.05 */
  float head_margin, wheel_margin;         /* box round a segment for the rider / wheel tests: 0.38, 0.2 */
} br_bike_tuning;

void br_bike_tuning_default(br_bike_tuning *out);

/* Per-bike constants. Adding a bike is adding a table entry (see br_sim.c). */
/* Abilities a bike can have (not in the game). The ability input turns the bike's one on and off.
 * Magnet, monster and plane are the Bike Race Offline mod's bikes (its MaxMagnet, MaxMonsterBike and
 * MaxPlaneBike), each with that mod's own physics; they also bring their own wheel size and frame. */
typedef enum br_ability {
  BR_ABILITY_NONE = 0,
  BR_ABILITY_PHASE = 1,   /* while on, the bike is a full ghost: it touches no line and cannot crash */
  BR_ABILITY_MAGNET = 2,  /* while on, lines within 0.72 pull both wheels in */
  BR_ABILITY_MONSTER = 3, /* big wheels, soft rider springs; while on, the suspension extends (a jump) */
  BR_ABILITY_PLANE = 4,   /* small wheels and wings: lift and drag always (brake folds the wings); no input */
  /* All three at once (an experiment): the monster's frame, wheels and suspension, the plane's wings, and two
   * inputs: the ability input phases (a full ghost), the second ability input extends the suspension (a jump). */
  BR_ABILITY_PHASE_MONSTER_PLANE = 5,
  /* Another three (an experiment): the plane's frame, wheels and wings, the ability input phases, the second
   * ability input works the magnet. */
  BR_ABILITY_PHASE_MAGNET_PLANE = 6,
  BR_ABILITY_COUNT
} br_ability;

/* True when the ability input does something for this ability (the plane's flies without it). */
bool br_ability_uses_input(uint8_t ability);
/* True when the second ability input does something: the Phase Monster Plane bike (its jump) and the Phase
 * Magnet Plane bike (its magnet). */
bool br_ability_uses_input2(uint8_t ability);
/* What an ability gives a bike (the Phase Monster Plane bike has three of them). */
bool br_ability_phases(uint8_t ability);
bool br_ability_monster(uint8_t ability);
bool br_ability_plane(uint8_t ability);
bool br_ability_magnet(uint8_t ability);

/* The ability's name, "none" for BR_ABILITY_NONE. */
const char *br_ability_name(uint8_t ability);

typedef struct br_bike_params {
  const char *id;
  const char *name;
  float top_speed;
  float power;
  float brake;
  float lean_gain;
  float wheel_torque; /* visual wheel spin only */
  float front_x, rear_x;
  br_vec gravity;
  float level_mult; /* upgrade-level substep multiplier, 1.0 at level 0 */
  bool unbreakable;
  bool body_collides;
  bool reverse;
  bool all_wheel;
  int32_t extra_chances; /* the game's extra-chance power (not simulated) */
  int32_t game_type;     /* the game's bike type number, -1 for the built-in table */
  /* Not in the game: the bike's special ability (br_ability), worked by the ability input. A byte, the
   * place and size the old `bool phase` had, so phase = 1 reads the same. */
  uint8_t ability;
  bool tuned; /* use `tune` instead of the game's constants */
  br_bike_tuning tune;
  float time_scale; /* the physics' time runs this much faster than the clock's (the iOS Rainbow bike: 1.68); 0 is 1 */
} br_bike_params;

/* The radius the physics gives a bike's front or rear wheel (contact distance and ground spring rest). */
float br_bike_wheel_radius(const br_bike_params *bike, bool front);

enum { BR_RIDER = 0, BR_FRONT = 1, BR_REAR = 2, BR_MASS_COUNT = 3 };

typedef enum br_state {
  BR_STATE_NONE = 0,
  BR_STATE_THROTTLE = 1,
  BR_STATE_BRAKE = 2,
  BR_STATE_COAST = 3,
  BR_STATE_CRASHED = 4,
} br_state;

typedef struct br_mass {
  br_vec pos, vel;
  float mass;
  float angle; /* degrees, visual */
  float spin;  /* degrees per second, visual */
} br_mass;

typedef struct br_input {
  bool throttle;
  bool brake;
  float tilt; /* game tilt value, already clamped to [-0.5, 0.5] */
  bool ability; /* the ability input: only a bike with an ability (br_bike_params.ability) reads it */
  bool ability2; /* the second ability input: only a bike with two (br_ability_uses_input2) reads it */
} br_input;

/* Everything that changes during a run. Plain data: copying it is a snapshot. */
typedef struct br_bike {
  br_mass m[BR_MASS_COUNT];
  /* The body: the masses simulated together, in order. The rider leaves it on a crash. */
  int8_t body[BR_MASS_COUNT];
  int8_t body_count;
  int8_t rider, front, rear; /* role lookup, refreshed from the body list */
  br_state state;
  bool rear_touch, front_touch;
  bool crashed;
  bool finished;
  bool ability_on; /* the bike's ability was on in the last frame */
  bool ability2_on; /* the second ability was on in the last frame (in what was padding: the layout is unchanged) */
  uint16_t tool_mark; /* free for a tool's own use, copied with the state; the game never sets it (the rest of
                       * the padding) (the bruteforce search: whether the bike has taken off, or its ground ticks) */
  int32_t bike_index;
  float hang_time; /* seconds a line has cut between the rider and both wheels (the hanging fix); so a bike
                    * saved before it existed is this struct without it and what follows */
  /* The offline mod's ability bikes (zero for every other bike); after hang_time, so a bike saved before
   * them is this struct without them. Monster suspension (MaxMonsterBike.Suspension): */
  float monster_ride;  /* rideExtension: how far the suspension is out, 0..0.22 */
  float monster_boost; /* boostTime: the kick left after the ability went on */
  bool monster_seen;   /* hasContactHistory */
  bool monster_held;   /* wasHeld: the ability was on in the last substep */
  /* Plane (MaxPlaneBike's maxPlane* fields): */
  float plane_airborne; /* seconds with neither wheel down, up to 0.4 */
  float plane_recovery; /* landing recovery after the front wheel touches alone, from 0.18 */
  float plane_runway;   /* runway lift, blended in while rolling and out after takeoff */
  /* The plane's wake, for drawing only (nothing in the physics reads them): how strongly the wings
   * trail air now (MaxPlaneBike's maxPlaneTrail) and the time the wings have been flying (maxPlaneTrailTime). */
  float plane_trail, plane_trail_time;
} br_bike;

/* The game's ghost hanging fix (8.33.0, switched on by the remote setting ghost_hanging_fix_enabled):
 * an unbreakable bike without body collision that has a line between its rider and both wheels for
 * 0.4 s is flipped over that line. On by default; a project keeps its own value. */
void br_set_hanging_fix(bool on);
bool br_hanging_fix(void);

/* The game rounds the clamped tilt to the nearest 1/4096 since 8.33.0 (Ca/B.B there: Math.round(tilt * 4096) / 4096);
 * before, it used it as it is. Off by default. */
void br_set_tilt_rounding(bool on);
bool br_tilt_rounding(void);

/* Converts a device tilt angle in degrees to the game's clamped tilt value, rounded or not. */
float br_tilt_convert(float degrees, bool rounded);
/* The same as br_set_tilt_rounding has it. */
float br_tilt_from_degrees(float degrees);

bool br_track_load(br_track *track, const uint8_t *data, size_t size);
/* Readies a loaded track for faster stepping. Optional, and the physics is the same bit for bit: for a track that
 * is going to be ridden. A track whose lines change has to be loaded (and prepared) again. */
void br_track_prepare(br_track *track);
void br_track_free(br_track *track);

const br_bike_params *br_bike_get(int32_t index);
int32_t br_bike_count(void);

/* Replaces the built-in bike table with bikes read from the user's APK (see br_import.h). The
 * table is copied, names included. A count of 0 restores the built-in table. */
void br_bikes_set(const br_bike_params *bikes, int32_t count);
/* True while an imported table is in use. */
bool br_bikes_imported(void);

/* Custom bikes: not in the game, made in the editor for testing. They sit outside the bike list, at
 * bike numbers BR_CUSTOM_INDEX + k. Slots below BR_CUSTOM_FIXED are fixed: 0 the phase test bike, then the
 * offline mod's Magnet, Monster and Plane bikes, then the Phase Monster Plane and Phase Magnet Plane bikes;
 * br_custom_add appends after them.
 * br_custom_get returns the slot to change in place (its id and name are kept by the table). */
#define BR_CUSTOM_INDEX 100000
#define BR_CUSTOM_FIXED 6
#define BR_MAX_CUSTOM 64
int32_t br_custom_count(void);
br_bike_params *br_custom_get(int32_t k);
int32_t br_custom_add(const br_bike_params *bike, const char *name); /* the new slot, or -1 */
void br_custom_set_name(int32_t k, const char *name);
void br_custom_remove(int32_t k); /* slots after it move down one; the fixed slots stay */
void br_custom_reset(void);       /* back to only the fixed bikes */

/* Places a fresh bike at the track's start point. */
void br_bike_spawn(br_bike *bike, const br_track *track, int32_t bike_index);

/* Advances one 60 fps frame: all substeps, then the crash and finish checks. */
void br_frame(br_bike *bike, const br_track *track, const br_input *input);

#define BR_TICKS_PER_SECOND 60

#ifdef __cplusplus
}
#endif

#endif
