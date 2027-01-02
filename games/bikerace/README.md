# Bike Race module

Bike Race implementation by spooklol.

A FrameTee game module for Bike Race (Top Free Games). It simulates the bike on a built-in track,
deterministically, at 60 ticks per second, so FrameTee's editor (timeline, seeking, prediction)
works on it the same way it does for any FrameTee game.

This module contains **no game code and no game data**. The physics in `br_sim.c` is an independent
implementation of the game's behaviour. Tracks (and the picker thumbnail) are made by each user from
their own copy of the game by dropping its APK onto FrameTee, and never committed
(`data/games/bikerace/tracks/` and `thumbnail.png` are git-ignored), the way the TrackMania module
handles its game data; `data/games/bikerace/README.txt` is the user-facing version.

## View

The Render settings have separate **Bike art**, **Background**, **Track art**, **Hitboxes** and
**Tilt indicator** controls. Bike bodies, map background layers, and track surface strips
are imported from the user's APK. Hitboxes show wheel circles (radius 0.1, white in the air, grey
while touching the ground), the rider's crash radius (0.05, red), rider-to-wheel crash lines, frame
spring, and track segments with their endpoints. The prediction draws each wheel's path in the same
colours. The finish is drawn as the corner the rider point must pass (right of and above the finish
point).

The bike is put together the way the game's renderer does it: both wheels first, 0.2 wide, on the
wheel masses and turned by their own angle, then the body over them (its art K.P[type] wide, cropped,
and offset by (0, -0.11) + K.Q[type] along the wheelbase from the rider mass). Shared wheels come from
the level's own world atlas, in the drawing the game picks by type (Halloween the second, Ultra,
Rainbow and Moon the third, the rest the first); Santa and the Black Friday bikes use their own wheel
files. After a crash the wheels stay and the body is hidden.

**Render tilt indicator** (on by default) shows the phone in the top right corner of the view: a
landscape rectangle turned by the tick's tilt input over a faint level line. It is drawn in recordings
too.

**Show inputs** (off by default) shows brake and gas under it, lit while held, and the ability inputs of
a bike that has them. **Show timer** (off by default) shows the run's time at the top, by the game's
clock; it stops at the finish or a crash. It looks like the
times the game writes over the track (it has no running clock of its own). Both are drawn in videos too.

Once the bike finishes, it stays frozen where it crossed the line: later ticks keep the bike and the
camera where they were, while the timeline goes on.

## Camera

"Follow rider" (the default, and always used while recording) is based on the game's framing: it
aims at the bike's centre of mass and zooms out with speed, from 3 to 5 units of visible height, easing
towards both at the game's rate. Two things differ from the game, to keep the bike nearer the middle
of the view: ahead of the bike it looks 0.6 x as far as the game does (the game leads by 0.9 x the
zoom, a few levels less; `BR_CAMERA_LEAD_SCALE` in `bikerace_game.c`), and up and down it stays level
with the bike, with no lag (the game leads vertical speed and stops 0.2 below the track's lowest
point). It is stepped once per tick and stored in each snapshot, so seeking reproduces it exactly. The
visible height is kept whatever the window's shape.

When a map opens, the view starts where the game starts a level, in any camera mode.

## Inputs (per tick)

| Field    | Type  | Meaning |
|----------|-------|---------|
| throttle | bool  | accelerate (held) |
| brake    | bool  | brake; wins if both are held |
| tilt     | float | device tilt angle in degrees, `+` tilts left (front wheel up) |

The game turns tilt into `clamp(sin(angle), -0.5, 0.5)`, so anything beyond about ±30° saturates,
and tilt is kept within ±30°. Since 8.33.0 it then rounds the value to the nearest 1/4096, and so does
a project made with 8.33.0 or newer (see **Tilt precision**).
Controls > **Bike Race** has three ways to ride; the arrows at the top pick one:

- **Keyboard** (the default): D = throttle, A = brake; K = tilt left by 30, L = tilt right by 30, `;` = tilt
  left by 5, `'` = tilt right by 5, each while it is held: the tilt is 0 when they are let go. The mouse tilts
  too, from 0 after a key.
- **Nudge**: the same keys, but each press nudges the tilt, which then holds until the next press; and the mouse.
- **Controller**: the left stick tilts and the triggers are throttle and brake, with buttons for
  play/pause, rewind, frame steps, savestates, speed, recording and the abilities. The keyboard still
  works for everything else. The tilt is where the stick is, also after loading a savestate.

With **Keyboard** and **Nudge**, the mouse tilts too while recording: moving it left tilts left and moving it right tilts right, by
how far it moves from where the tilt was when recording started (about 1.4° per 100 pixels by
default, so full tilt takes about 2100 pixels; within ±30°). The mouse's position keeps counting past
±30°: after moving it to what would be 40°, the tilt stays at 30° until the mouse is back where 30°
was, then follows it down. The keys of **Nudge** still nudge the tilt, and the mouse carries on from the
nudged value. Loading a savestate puts the mouse back where it was on the bar when the savestate was
made, and the tilt follows it. The mouse is captured while recording (Esc stops recording; the savestate keys
work as usual). The sensitivity and a switch to turn it off are there too; off also
gives the mouse back while recording. The tilt field is flagged `FT_INPUT_FLAG_RECORDING_MOUSE_X`,
which does not change project compatibility.

The tilt indicator (top right) has a bar under it, from left to right, with a mark for where the
mouse is while recording: blue within ±30°, orange past it (the bar shows up to ±45°, with notches at
±30° and 0; left is a left tilt). When not recording, a faint mark shows the tilt instead.

### Savestates

The module turns on the editor's savestates (`FT_CAP_SAVESTATES`). **Savestate** (the mouse's forward
side button, Mouse X2, by default) remembers the selected track's tick; nothing on the timeline
changes. **Load savestate** (Mouse X1) jumps back to it. While recording it also clears that
track's inputs after it (snippets that start there or later are removed and one running across it
ends there), so the timeline ahead is empty, and recording goes straight on from the savestate, so
a part of a run can be retried over and over. Outside recording it only moves the playhead.
Loading is not an undo step (the take recorded since is one, when recording stops). Both keys are
under Recording in Controls. Previous/Next Frame also have the side buttons by default; where a
button is bound to both, the savestate wins. The savestate is kept until another is saved or a project is
opened; a green flag on the timeline's ruler shows where it is, and a small green square on the track
shows where the bike was (the middle of its wheels).

## Timing

One FrameTee tick is one 60 fps frame of the game: 6 physics substeps of 1/360 s each, exactly as the
game runs on a phone holding a steady 60 fps. The crash check and the finish check run once per tick,
after the substeps, as in the game, in the game's order: the crash check, then the finish (which wins
the race even on the frame the bike crashes), then the level's bounds: a rider more than 1 to the left
or right of the track's extent, or 0.5 below its lowest point, ends the run as a failure (shown as a
crash).

## Getting tracks: dropping the APK

Bike Race has no level files: it builds each world's levels in code when the world loads (worlds 1-10
from drawing calls, later ones from encoded strings). So the start screen asks for the APK, and
`br_import.c` runs that code:

1. **Read the APK** (a zip; a `.apks`/`.xapk` bundle is a zip of APKs) and its `classes*.dex`.
2. **Run the world loader** in a small Dalvik interpreter: the game's own bytecode, with a minimal Java
   library (lists, maps, strings, boxing, `Math`, `ByteBuffer`, Android's `RectF`). Calls that leave
   the level code for platform services answer with their defaults, as the game does when a service
   has no value: Firebase remote config (`AppRemoteConfig`, by name), any never-started service
   singleton (by shape: a static getter of its own class that throws `IllegalStateException`), and
   Android calls on objects such a service would have held.
3. **Write** each level as a `.brtrack` plus `index.txt`, bike sprites (`mNN.webp`, and from 8.34.2 on the
   other styles `mNN_skin1.webp`, `mNN_skin2.webp`), wheel assets,
   world atlases, track textures and each level pack's card (`world_*_default.webp`,
   `christmas_level_card_default.webp`) into `bike_assets/`, and the largest launcher icon framed as
   `thumbnail.png`, into the module's data directory.
4. **Build every bike** with the game's own code and write `bikes.txt` (see Bikes below; bikes from
   other versions and mods are added afterwards with **Add bikes from APK...**).

The import runs on a worker thread, started from the start screen (the drop zone, "Choose APK..."
or **Import tracks from APK...**). Dropping uses the engine's
`dropped_files` call (ABI 38).

The game's server can add a starting ramp to World 1 Level 1 (the remote flag `start_ramp_enabled`);
the import leaves it out, as the game does without its server.

The level code is found by its shape, not by its obfuscated names, so a new version of the game, and any
world it adds, imports without a change here (`find_level_code` in `br_import.c`; it is `kb.h` in 8.33.0,
`jb.g` in 8.32.0). If a future version does not import, `BR_IMPORT_TRACE=1` logs the code found, throws and
library calls answered with defaults, which is the place to start.

**Checked** with Bike Race Free 8.32.0: all 208 tracks byte-identical to tracks dumped from the running
game (`bikerace_importcheck <out> <apk> --ref <dumped tracks>`), about 3 s. 8.33.0 gives the same 208
tracks and track art, byte for byte.

Track file layout (`.brtrack`, big-endian): float header size (36), int, float, float[3] level values,
float2 start, float2 finish, then x1, y1, x2, y2 per segment.

A track may have no segments at all: **Open blank level** gives one (start 0,0, finish 290,-5; older
projects keep the floor their blank level had), and the track editor can delete every line. With no
lines, the out-of-level check uses the start and finish as the level's extent. The track editor moves the
start and finish by dragging them with Select, or by number in its **Start** / **Finish** fields.

## Extra worlds (not in the Android 8.33.0 APK)

Listed in `tracks/extra_index.txt` (an APK re-import leaves it alone; a world the
imported APK has too is taken from the APK; Remove APKs deletes it):

- World 27 "Dunes 3", from Bike Race Plus 10.2 (Android): `python tools/plus_world.py <ag.smali> <tracks dir> 27`
  on the class apktool decodes as `com/topfreegames/bikerace/j/ag`. Drawn with the Dunes art.
- Worlds 1000 "Rainbow Speed" and 1001 "Moon Gravity", the iOS game's challenge worlds (Bike Race Pro 7.15.2):
  `python tools/ios_worlds.py <the .ipa> <tracks dir> [<more .ipa>...]` (needs the 8.33.0 tracks imported
  first). On iOS these worlds give every bike the Rainbow or Moon Bike's effect; the module does not, so ride
  them with those bikes. Their art is the iOS atlases `bikerace_textura_speed_world` and `_moon_world` (the
  Android atlas layout), which the tool converts to WebP in `bike_assets/` from whichever IPA has them
  (Bike Race Ultra 1.0 has both, 7.15.2 Pro only the speed one; needs ffmpeg with libwebp).

The three worlds' levels are all built from level data (no hand-set segment types), so the drawing data the
module works out for them is what the game's level builder gives; the import's `.visual` files are only needed
for the levels the game builds in code.

The tools are in the BoelRace repository's `tools/` folder. Levels in the event world the live game downloads
(world 1000 on Android) are not in any APK.

The start screen's **Tracks** tab shows the level packs with the pictures from these cards, straightened and cut
out of their frames; click one for its levels. As in the game, later editions of a pack (Desert 2, Desert 3)
have the first one's picture. The iOS worlds have none and show their first level's outline, as every pack does
until the APK is imported again when the tracks come from an older FrameTee.

## UCLs (user created levels)

With this, every UCL map on the breaddev server can be opened in FrameTee and ridden with almost any
bike, including bikes from modded versions of the game (add them with **Add bikes from APK...**).

The start screen's **UCLs** tab lists the user created levels of a level server laid out like the
game's own (`s3.amazonaws.com/bikerace-editor-facebook-prod.topfreegames.com`, which the game reads
in `lb.c`/`lb.f`/`kb.d`): `<server>/featured/today` and `<server>/featured/event` (JSON:
`{"levels":[{"id","title","thumb_url"}, ...]}`), `<server>/tracks/<id>` (the level, already in the
`.brtrack` layout below) and `<server>/thumbs/<id>.jpg`. The game's own bucket has the same layout (its featured lists are
gzip-compressed and frozen since 2018).

The dropdown next to the code box picks the server: **Normal** is the game's own, **BR Plus** (the default) is
`https://e.breaddevv.com/bikerace-level-editor-xk0g1ip0vecy87dk2osaic2zn`, and **Custom** shows a box to type
another one's address in. The choice is remembered.

Click a level, or type its 6-character share code (like `zt4c0h`) or its 32-character ID and press
**Open**. A code becomes the ID the way the game's "search by code" does it (`lb.f.c`): the upper-case
hex MD5 of the salt `b869d9e6889f728cb9f5` followed by the code. The level is downloaded into the module's cache
(`<config>/games/bikerace/ucl_<id>.brtrack`, with its title and thumbnail) and opens as
`bikerace:ucl_<id>`. It is named by its share code, "UCL zt4c0h", when that is known (it was
opened by code, or its title is its code, as on the default server, checked against the ID with the
rule above), otherwise "UCL: <title>". Saved projects take the same name (see Saving below). A level
downloaded once still opens when the server cannot be reached. Downloads run on background threads
(`br_ucl.c`, libcurl). Levels too big to simulate (over 64 M entries in the game's segment lookup
table) are refused with a message.

UCLs are drawn with World 1's art: its background and its track.

## Saving

**File > Save As** starts with a name that sorts saved projects by map, then time:
`<map> - <time> - <bike>`, such as `Desert 1 1 - 6.850s - Regular Bike` or
`UCL zt4c0h - 5.567s - Ultra Bike`. The time is the game's for the first track's run, wherever on the
track the bike crosses the line (coasting over it after the last input counts, up to 10 s after the
track ends); a run that does not finish says `unfinished`.

## Replays

**Replay** in the Players window takes a multiplayer link (`bikerace.me` or `me.breaddevv.com`), or a link to
watch someone's run (`bikerace://watch?...`; only its player counts, not its level and bike), and adds
the linked player's fastest finished run on the open level, with the selected track's bike, as a new group.
**Search maps with MP link** on the start screen lists every map and bike the player has a finished run of;
clicking one opens the map with that bike and the replay.
**Open link file...** there takes a text file with any number of links and lists the runs of all their players.
Its runs and replays are saved in the module's cache, so opening it again (a button with its name) needs no
download; right-click the button to look for new runs.
A link names a player. Their runs are those of their multiplayer matches and their single player records. A match
keeps only its last two races, so older ones are gone; a record stays, so a link file's records are not saved in
the cache but downloaded when clicked. The game stores
ten poses a second; the ticks between are interpolated. A replay has no inputs. The search uses the game's
own match store, read only, with an anonymous device id kept in the module's cache (`br_replay.c`).

## Playing a TAS back in the real game (videos)

The module's `brtas` exporter writes a track's run (`.brtas`: level id, tick count, then throttle,
brake and tilt per tick from tick 0). It has no menu entry.

The playback mod and the recording script below are the author's own tooling and are **not part of
this repository** (or published); the `.brtas` layout is documented here so other tools can read
it. The playback mod replays a `.brtas` in a patched copy of the game, which draws itself as usual:

- while `files/run.brtas` exists, the game's physics clock advances exactly 1/60 s per frame and each
  physics step takes its inputs from the file instead of touch and tilt;
- starting the level begins the run at tick 0; after the last tick normal controls return;
- `files/tas_status.txt` traces the run (rider position every 60 ticks) for comparison with FrameTee.

A recording script pushes the run, restarts the game, and screen-records the run once the level is
started. Checked on World 1 Level 1 with throttle held: the game matched the module's rider position to
every logged decimal through the crash at tick 448.

## Bikes

The bikes come from the APK too, built by the game's own code. The bike code is found by its shape,
not by its obfuscated names, so it works with any version of the game and with mods (checked with
8.32.0 and 7.7.9):

- the bike class is the one whose constructor takes (type enum, 5 floats, position, 2 floats,
  gravity, 2 booleans), the same in every version seen;
- which field holds which value is learned by building marker bikes through that constructor (and
  its longer variants for reverse, all-wheel drive and extra chance);
- every bike type the enum defines is built by the factory (the static (type, position) method that
  gives the most distinct bikes), festival bikes through the class that turns a festival description
  into a bike, with the powers the game keeps per type; the game's unused placeholder types are
  skipped;
- body art, its scale, offset and crop, and a bike's own wheel art come from the static maps keyed by
  bike type in classes whose static initializer reads the type enum, with drawable ids resolved to
  files through `resources.arsc`;
- names are the ones the game shows: its name method (of the type's (Context) -> String methods,
  the one giving short, distinct names; called with a Context whose `getString` reads the APK's own
  string table, default language), so "Hog Bike", "Touchdown Bike", "Love Bike"; festival bikes, which
  that method leaves empty, take the name from the game's built-in festival table ("Thunder Phantom",
  "Grim Reaper", ...), and are built from that table's descriptions. Only a type the game names
  nowhere gets a name made from its type ("World Cup USA").

`BR_BIKE_TRACE=1` logs what the scan found (class, fields, tables) and what failed.

**Importing.** The track import takes Bike Race 8.32.0 to 8.34.2 (`BR_NEWEST_VERSION` in
`br_import.h`: a newer game may ride differently, so raise it only once its physics were checked) and writes the full bike list. **Add bikes from APK...** (start screen) then takes an
APK of any version or a mod and appends every bike that looks new: stats, layout or art unlike every
bike already listed. Nothing is replaced: a mod that changes a bike under its old id (most do) gives
a new entry with the name the mod gives it and the APK file after it, such as `Vortex Bike (vortex)`
(id `valentines@vortex`), and its art is copied as `<apk>_<file>` so it cannot overwrite other art. Adding the same APK again adds nothing.
Added bikes go at the end, so bike numbers already in use stay the same. A reimport of the game
resets the list: the added bikes and their copied art are removed (add the mods again to get them
back).

A bike without art of its own (a mod that gives none, or an image that does not load) is drawn
with the Regular bike's art and layout.

**Bike styles.** 8.34.2 has two more looks for 26 of its bikes (its Choose Bike Style screen). For a bike
that has them, the **Bike Race Player** panel shows a **Style** button next to the bike's name, which opens
pictures of its styles, 1 (the bike's own look) to 3; a click takes one. The style is part of the track's starting state (`bike_style`: game type * 10 + style, so it only applies to
that bike), saved with the project and used in exported videos; it changes nothing but the look. The
crops and offsets (`kBikeStyles`) are the game's own (`Ca/X`). An import of an older version has no
styles, and the button is not shown.

**Phase Bike.** Bike Race Deluxe's (its bike 80), custom bike 2000. Its art comes from the Deluxe APK:
**Add bikes from APK...** copies `assets/max/phase_body.png` and `phase_wheel.png` into
`offline_assets/`; without them it has Regular's art. The body is drawn as Deluxe draws it, a grid whose
fork and swingarm follow the wheels (`draw_phase_body`), at 22% opacity while it phases. Checked against
Deluxe's own physics code, run on an emulator with the same inputs: 24 levels, 17,803 ticks (1,331 of
them phasing), every rider and wheel position equal bit for bit.

**Remove APKs** (start screen, after a confirmation) deletes everything the imports wrote: tracks,
`bikes.txt`, `bike_assets/`, `thumbnail.png` (only the file types an import writes; `README.txt` and
`shaders/` stay), and goes back to the setup screen.

Checked: the 8.32.0 import gives 82 bikes equal bit for bit to the bikes read through the game's
known names, and the 17 built-in entries equal the imported bikes of the same type; four 7.7.9 mods
added 9 modded bikes between them, and a 7.9.4 mod none (its bikes are unmodified).

The scan runs game code it has not seen before, so it runs under limits: each call gets a step budget
and a 32 MB memory allowance (some classes the table search initializes, such as screens, would
otherwise allocate gigabytes), and an import stops at 1 GB in all.

`bikes.txt` (in the module's data directory) starts with `BRBIKES 1`, then one tab-separated line per
bike: game type number, id, name, then a space-separated block of the physics (top speed, power,
brake, lean gain, wheel torque, front x, rear x, gravity x, gravity y as IEEE float bits in hex; then
unbreakable, body collides, reverse, all-wheel, extra chances as integers) followed by the layout
(scale, offset x, offset y, crop width, crop height, hex), then the body art file and the wheel art
file in `bike_assets/` (`-` for none). Floats are stored as bits so the physics stays bit-exact.

Without `bikes.txt` (no import yet) the module uses its built-in table, `kBikes` in `br_sim.c`: one
entry per distinct set of physics in Bike Race 8.32.0, with 8.33.0's Doorbuster brake.

**8.33.0 physics changes.** Turbo bikes (Doorbuster and the festival turbo bikes: Super Trooper,
Cheetah, Free Wheel, Blue Angel, AWDavidson, Thunder Phantom, Bandida) brake at 24, not 12: the game
dropped the remote setting `android_turbo_brake_ios_parity_enabled` and always uses its 24. An 8.33.0
import gives those stats; a project made on the old ones gets the bike mismatch dialog, where **Keep
saved stats** keeps riding the old brake. And the **ghost hanging fix** (remote setting
`ghost_hanging_fix_enabled`, which the offline module cannot read): an unbreakable bike without head
collision that has a line crossing both its rider-front and rider-rear frame lines for 0.4 s (lines
from the x-bucket at the first body mass) gets its wheels swapped and its rider mirrored through their
midpoint. It is a project setting, the **Ghost hanging fix** checkbox at the bottom of the **Bike Race
Player** panel: off by default (the game's own default when the remote setting is not fetched, and
what the live game seems to do), saved with the project (project data version 4 keeps it). The timer is the bike's last field (`hang_time`); worlds saved without it still load.

**Tilt precision.** 8.33.0 and newer round the tilt to 1/4096 (`Ca/B.B`), 8.32.0 does not, and a run
made one way rides differently the other way. The import keeps the APK's version in `apk_version.txt`
(without one, a Doorbuster brake of 24 means 8.33.0 or newer). New projects ride as that version does,
and project data version 9 keeps the version: a `.tasp` only opens with the exact version it was made
with. Older projects do not say, so they go by the tilt: they count as made without rounding, unless
their tilts are all steps of 1/4096, which opens with any version; saving one makes it one for the
imported version. Runs from the
command line (`--check-finish`, `--render-video`) are not refused: they ride as the project was made.

A track's bike is part of its starting state. In the **Bike Race Player** panel's **Starting state**,
click a bike in the list (**Vanilla** lists the game's bikes by their game bike type, unused types
greyed; **Modded** the added ones, shown once there are any). Hovering a bike shows its ID name, the game's own name for the type (its bike enum, `Ca/c` in 8.33.0:
`REGULAR`, `WORLDCUP_USA`, `BLACK_THUNDER`...), and its stats.
The unused types are named too: 21 is the Daily Bonus Bike (save key `Bike_DailyBonus`, decoded from
`Ca/J`'s encrypted save strings; never named or unlocked in the game), and 80-89 are the iOS Duels
bikes, named from the iOS 8.3.1 Duels build. None of them can be picked: Android has no bike for them. The bike
can only be set before the first tick, where it is placed exactly as the game places it. A track
stores its bike as a code: the game's bike type for a vanilla bike (Thunder Phantom 69), 1000 + n for
added bike n, so a reimport or mods added in another order do not change a vanilla bike. Projects
also keep each track's bike id and stats; when a project opens and the bike under that code rides
differently, a dialog asks which bike the track should start on, or
**Keep saved stats** rides the bike exactly as it was saved (with Regular art); the project keeps
that choice, and the bike is added back by itself whenever the project opens. Exports add a `bike <id>` line so
the same bike can be picked in the game before playing the run back.

The Rainbow and Moon bikes are imported with Bike Race Plus 10.2's numbers, not 8.33.0's (which gives both the
regular bike's): Rainbow top speed 210, power 42, brake 20, lean 2, gravity -11.25; Moon gravity -0.66015625
(0.165 of -4, as on iOS). So for these two bikes the module differs from the live Android game on purpose; they are listed as
the iODroid Rainbow and Moon bikes. The iOS game's own (8.3.1) are added after the imported ones, as 978 and 979:
both are the regular bike, the Rainbow with its physics running 1.68 times as fast, the Moon with 0.165 of its gravity.

## Engine changes this module relies on

- `ft_engine_api.import_recording` and `ft_game_module.recording_request` (ABI 39,
  `src/user_interface/recording_import.c`): the module brings in replays itself.
- `include/frametee/game_abi.h`, `src/user_interface/timeline/` and `src/user_interface/keybinds.c`:
  the savestate capability (`FT_CAP_SAVESTATES`), its keybinds and ruler flag.
- `FT_INPUT_FLAG_RECORDING_MOUSE_X` (`game_abi.h`, `src/engine/input_record.c`,
  `src/renderer/graphics_backend.c`, `src/main.c`, `timeline_interaction.c`): horizontal mouse
  movement turns a float field while recording, with its settings in Controls (`src/system/config.c`).

- `src/user_interface/timeline/timeline_interaction.c`: while recording, game keys stay live when a
  panel other than the viewport has focus (unless a text field is being typed in).
- `src/user_interface/user_interface.c`: a directed camera may set the zoom, not only the position.
- `src/renderer/graphics_backend.c`: when a 2D level opens, a game with a directed camera frames the
  opening view; files dropped onto the window are kept for the frame (`ft_engine_api.dropped_files`).

## Building and checking

The module builds with the rest of FrameTee. `bikerace_simcheck <track> [ticks]` runs a track headless
with throttle held and reports whether two identical runs match bit for bit.
`bikerace_importcheck <out_dir> <apk>... [--ref <tracks_dir>]` runs the APK import headless
and compares every track with a reference set.

Floating point must stay strict IEEE single precision: the CMake file disables FMA contraction and
fast-math. Do not add `-ffast-math` or `-march=native`.

## Known gaps

- Level items (objects stored with some levels) are not simulated.
- Extra chance (a festival power) is imported and listed but not simulated.
- A live festival's bikes are defined by the event the game downloads; the import uses the powers
  the game keeps for each festival bike type, which is what the game falls back to.
- Upgrade levels (extra substeps per frame) are supported by the bike table but not exposed.
- Level numbers for the per-level camera lead assume the game counts levels from 1.
