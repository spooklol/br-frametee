/* Replays from Bike Race's multiplayer.
 *
 * A multiplayer invite link names a player. Their matches are in the game's own match store, which
 * the official game and BR Plus (me.breaddevv.com links) share; a match holds its last two races,
 * each run with its bike, time and ghost: ten poses a second. br_replay finds the linked player's
 * fastest finished run on one level with one bike and hands it to the engine as a recording, in a
 * small text format of its own (what projects keep):
 *   brreplay 1
 *   player <name>
 *   world <n>
 *   level <n, from 1>
 *   bike <the game's bike type>
 *   time <seconds>
 *   samples <n>
 *   <x> <y> <angle>      per sample, as the game stores them: x100, the angle in radians
 * Only reads are ever sent: the player's own row, then their matches. */
#ifndef BR_REPLAY_H
#define BR_REPLAY_H

#include <frametee/game_abi.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct br_replay {
  char player[64];
  int world, level; /* level from 1 */
  int bike;         /* the game's bike type */
  float time;       /* seconds */
  int32_t last_tick; /* the tick the finish is crossed on */
  int count;        /* samples in use */
  double (*sample)[3]; /* x, y, angle (unwrapped), game units */
} br_replay;

/* Reads the text format above; false with the reason. Free with br_replay_free. */
bool br_replay_parse(br_replay *out, const void *data, size_t size, char *error, size_t error_size);
void br_replay_free(br_replay *r);

/* The pose at a world tick (0 is the start): rider point and wheelbase angle. The samples are six
 * ticks apart; a curve through them fills in the ticks between. */
void br_replay_pose(const br_replay *r, double tick, double out[3]);
/* The last sample taken by a tick, as it is. */
void br_replay_sample(const br_replay *r, double tick, double out[3]);

/* Opens the Replay window. */
void br_replay_open(void);

/* What a replay has to match: the open level and the bike of the player's track. */
typedef struct br_replay_target {
  int world, level; /* level from 1; world below 1 when the level is not one of the game's */
  int bike;         /* the game's bike type, or -1 for a bike the game does not have */
  int64_t bike_code; /* the bike starting property's value for it */
  const char *level_name, *bike_name;
} br_replay_target;

/* The Replay window, once a frame. `opens` counts the levels opened so far (see br_replay_maps). */
void br_replay_ui(const ft_engine_api *engine, const br_replay_target *target, unsigned opens);

/* Names the target's level and bike, with the bike's code and the id the level opens by; false when
 * either is not there to open (the names are still set). */
typedef bool (*br_replay_describe)(br_replay_target *target, char *level_id, size_t size);

/* The start screen's list of the maps and bikes a link's player has runs of, drawn in place of the
 * tracks. A click opens the map; br_replay_ui then adds the replay, when `opens` has moved on. False
 * once the user goes back to the maps. */
bool br_replay_maps(const ft_engine_api *engine, br_replay_describe describe, unsigned opens);

/* Another level was picked: drops a replay still waiting for its map. */
void br_replay_forget(void);

#endif
