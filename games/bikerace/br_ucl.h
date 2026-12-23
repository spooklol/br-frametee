/* UCLs: Bike Race's user created levels, from a level server laid out like the game's own
 * (s3.amazonaws.com/bikerace-editor-facebook-prod.topfreegames.com):
 *   <server>/featured/today, <server>/featured/event   {"levels":[{"id","title","thumb_url"}, ...]}
 *   <server>/tracks/<id>                               the level, in the .brtrack layout
 *   <server>/thumbs/<id>.jpg                           its picture
 * Levels are downloaded into the module's cache and opened as "bikerace:ucl_<id>". */
#ifndef BR_UCL_H
#define BR_UCL_H

#include <frametee/game_abi.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BR_UCL_ID_PREFIX "ucl_"
#define BR_UCL_DEFAULT_SERVER "https://e.breaddevv.com/bikerace-level-editor-xk0g1ip0vecy87dk2osaic2zn"
#define BR_UCL_GAME_SERVER "https://s3.amazonaws.com/bikerace-editor-facebook-prod.topfreegames.com"

/* The UCL browser, drawn inside the start screen (its own tab). */
void br_ucl_browser(const ft_engine_api *engine);

/* For a level id after "bikerace:", such as "ucl_35DC...": the cached file. False for other ids. */
bool br_ucl_level_file(const ft_engine_api *engine, const char *id, char *out, size_t out_size);

/* The title the server gave a UCL (from the lists seen this session), or NULL. */
const char *br_ucl_title(const char *id);

/* A UCL's 6-character share code (like "zt4c0h") when it is known, or NULL. */
const char *br_ucl_code(const char *id);

/* Releases the thumbnails' textures. */
void br_ucl_shutdown(const ft_engine_api *engine);

void br_md5(const uint8_t *msg, size_t len, uint8_t out[16]);

#endif
