Bike Race support
=================

The Bike Race game module is included with FrameTee, but the game's levels
are not redistributed. FrameTee makes them from your own copy of the game:

1. Open FrameTee and pick Bike Race.
2. Drop your Bike Race APK onto the window (or click "Choose APK...").
   base.apk on its own is enough; a split install's APKs, or a .apks / .xapk
   bundle, work too.
3. After a few seconds the track list appears.

FrameTee reads the game's level code out of the APK and runs it, so the tracks
are exactly the game's. It also extracts the complete bike-and-rider sprites
used by the game, and takes the app icon for the game picker's thumbnail.
Nothing is downloaded and nothing on your phone is changed.

Getting the APK off your phone: an "APK extractor" or file manager app that
can share installed apps, or with USB debugging on:

    adb shell pm path com.topfreegames.bikeracefreeworld
    adb pull <the base.apk path it prints>

The import writes:

    data/games/bikerace/tracks/index.txt
    data/games/bikerace/tracks/w1_l0.brtrack
    ...
    data/games/bikerace/bike_assets/m00.webp
    ...
    data/games/bikerace/thumbnail.png

Bike Race 8.32.0 to 8.34.2 can be imported. Newer versions are refused until
their physics are known. To change versions, drop the other APK on the start
screen (or use "Import tracks from APK..." there).

A TAS only opens with the exact game version it was made with. Older TASes do
not say theirs: most of them need 8.32.0.
