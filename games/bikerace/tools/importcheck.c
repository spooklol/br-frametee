/* Headless check of the APK track import: br_import_apks on the given APKs, then (optionally) a
 * byte comparison of every generated track against a reference folder.
 *
 * usage: bikerace_importcheck <out_dir> <apk>... [--ref <tracks_dir>] */
#include "../br_import.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char *slurp(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long s = ftell(f);
  fseek(f, 0, SEEK_SET);
  unsigned char *b = malloc(s > 0 ? (size_t)s : 1);
  if (b && fread(b, 1, (size_t)s, f) != (size_t)s) { free(b); b = NULL; }
  fclose(f);
  *n = (size_t)s;
  return b;
}

static void progress(void *u, float f, const char *m) { (void)u; fprintf(stderr, "\r%3d%% %-30s", (int)(f * 100), m); }

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: %s <out_dir> <apk>... [--ref <tracks_dir>]\n", argv[0]);
    return 2;
  }
  const char *apks[32];
  int n = 0;
  const char *ref = NULL;
  br_import_options opt = {0};
  opt.progress = progress;
  for (int i = 2; i < argc; ++i) {
    if (strcmp(argv[i], "--ref") == 0 && i + 1 < argc) ref = argv[++i];
    else if (n < 32) apks[n++] = argv[i];
  }
  char err[512];
  const int tracks = br_import_apks(apks, n, argv[1], &opt, err, sizeof err);
  fprintf(stderr, "\n");
  printf("tracks: %d%s%s\n", tracks, err[0] ? "  note: " : "", err);
  if (tracks <= 0 || !ref) return tracks > 0 ? 0 : 1;

  char path[1200];
  snprintf(path, sizeof path, "%s/index.txt", ref);
  FILE *idx = fopen(path, "r");
  if (!idx) { printf("no reference index\n"); return 1; }
  int same = 0, diff = 0, missing = 0;
  char line[256];
  while (fgets(line, sizeof line, idx)) {
    int w, l, segs;
    char file[64];
    if (sscanf(line, "%d\t%d\t%63s\t%d", &w, &l, file, &segs) < 3) continue;
    size_t na, nb;
    snprintf(path, sizeof path, "%s/%s", ref, file);
    unsigned char *a = slurp(path, &na);
    snprintf(path, sizeof path, "%s/tracks/%s", argv[1], file);
    unsigned char *b = slurp(path, &nb);
    if (!b) { missing++; printf("missing %s\n", file); }
    else if (!a || na != nb || memcmp(a, b, na) != 0) {
      diff++;
      size_t at = 0;
      while (a && at < na && at < nb && a[at] == b[at]) ++at;
      if (diff <= 12) printf("differs %s (ref %zu bytes, got %zu, first diff at byte %zu)\n", file, na, nb, at);
    } else same++;
    free(a);
    free(b);
  }
  fclose(idx);
  printf("identical %d, different %d, missing %d\n", same, diff, missing);
  return diff || missing ? 1 : 0;
}
