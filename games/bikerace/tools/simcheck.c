/* Headless physics check: runs a track with a scripted input and prints the
 * rider trajectory. Used to sanity-check br_sim without the editor, and to
 * confirm two runs of the same inputs are identical (determinism).
 *
 * usage: bikerace_simcheck <track.brtrack> [ticks]
 * Script: throttle held throughout, tilt 0. Prints every 30th tick. */
#include "../br_sim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_all(const char *path, size_t *size) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = (uint8_t *)malloc((size_t)n);
  if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    buf = NULL;
  }
  fclose(f);
  *size = (size_t)n;
  return buf;
}

static void run(const br_track *t, int ticks, br_bike *out, int print) {
  br_bike bike;
  br_bike_spawn(&bike, t, 0);
  for (int i = 0; i < ticks; ++i) {
    br_input in = {true, false, 0.0f};
    br_frame(&bike, t, &in);
    if (print && (i % 30 == 29 || bike.crashed || bike.finished)) {
      const br_mass *r = &bike.m[bike.rider];
      printf("tick %4d  rider %9.4f %9.4f  vel %8.4f %8.4f  rear %d front %d%s%s\n", i + 1, r->pos.x, r->pos.y, r->vel.x, r->vel.y,
             bike.rear_touch, bike.front_touch, bike.crashed ? "  CRASH" : "", bike.finished ? "  FINISH" : "");
    }
    if (bike.crashed || bike.finished) break;
  }
  memcpy(out, &bike, sizeof(bike)); /* whole struct, padding included, so memcmp is meaningful */
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s <track.brtrack> [ticks]\n", argv[0]);
    return 2;
  }
  size_t size = 0;
  uint8_t *data = read_all(argv[1], &size);
  br_track track;
  if (!data || !br_track_load(&track, data, size)) {
    fprintf(stderr, "could not load %s\n", argv[1]);
    return 1;
  }
  const int ticks = argc > 2 ? atoi(argv[2]) : 1200;
  printf("segments %d  start %.3f %.3f  finish %.3f %.3f  buckets %d\n", track.seg_count, track.start.x, track.start.y, track.finish.x,
         track.finish.y, track.bucket_count);

  br_bike a, b;
  run(&track, ticks, &a, 1);
  run(&track, ticks, &b, 0);
  printf("determinism: %s\n", memcmp(&a, &b, sizeof(a)) == 0 ? "identical" : "DIFFERENT");
  br_track_free(&track);
  free(data);
  return 0;
}
