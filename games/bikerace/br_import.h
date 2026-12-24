/* Bike Race track import from the user's own APK.
 *
 * Bike Race builds its levels in code when it loads a world, so there are no level files to copy:
 * the importer reads the game's compiled code (classes*.dex) out of the APK the user drops onto
 * FrameTee and runs the level-building methods in a small Dalvik interpreter, then writes each
 * level in the module's .brtrack layout. It also builds every bike with the game's own bike code
 * (bikes.txt), extracts the bike, wheel and track art, and takes the launcher icon for the picker
 * thumbnail. Nothing of the game is shipped with the module;
 * everything comes from the user's copy.
 */
#ifndef BR_IMPORT_H
#define BR_IMPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The newest version of the game that can be imported: the last one whose physics are known to be the
 * module's. Raise it only once a newer version's physics have been checked (and brought over). */
#define BR_NEWEST_VERSION "8.34.2"

typedef struct br_import_options {
  /* Progress, 0..1, with a short message. May be NULL. */
  void (*progress)(void *user, float fraction, const char *message);
  void *user;
} br_import_options;

/* Imports from one or more APK files (a split install is several: base.apk plus its config
 * splits; a .apks/.xapk bundle is opened as the zip of those). A game newer than BR_NEWEST_VERSION
 * is refused before anything is written. Writes tracks, per-track render
 * metadata, bikes.txt, bike_assets/, thumbnail.png and apk_version.txt (the game's version, "8.33.0") under `out_dir`. Returns the number of tracks written, or -1 with a message in
 * `error`. */
int br_import_apks(const char *const *paths, int path_count, const char *out_dir, const br_import_options *options, char *error,
                   size_t error_size);

/* Adds the bikes of any version of the game, or of a mod, to the bikes of the last import: every
 * bike the APK's code builds that looks new (stats, layout or art unlike every bike already in
 * bikes.txt) is appended, named after the APK's file, and its art copied under that name. Existing
 * bikes are never replaced. Needs bikes.txt from br_import_apks. Returns the number of bikes added
 * (0 if none looked new), or -1 with a message in `error`. */
int br_import_add_bikes(const char *const *paths, int path_count, const char *out_dir, const br_import_options *options, char *error,
                        size_t error_size);

#ifdef __cplusplus
}
#endif

#endif
