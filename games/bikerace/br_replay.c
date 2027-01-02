/* Replays from Bike Race's multiplayer (see br_replay.h).
 *
 * The way to a replay is the game's own (com.amazon.aws.tvmclient, Ib/a, Wb/b):
 *   1. a short link is expanded by the site it belongs to, a full one already names the player id;
 *   2. an anonymous device id gets temporary read credentials from the game's token service;
 *   3. the player's row lists their opponents ("ops"), and a match's key is made of both ids;
 *   4. the matches are read without their ghosts, and the ghost of the chosen run on its own;
 *   5. the player's single player records are rows of their own table, by level and kind of bike.
 * All of it runs on a background thread; the window only watches. */
#include "br_replay.h"
#include "br_ucl.h"

#include <cimgui.h>
#include <curl/curl.h>
#include <frametee/icons.h>

#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* stb's inflate (the implementation is private to this file, as in br_import.c) */
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "stb_image.h"

/* (a test build points these at a local server) */
#ifndef BR_REPLAY_TOKEN_URL
#define BR_REPLAY_TOKEN_URL "https://bikeracetvm.topfreegames.com"
#define BR_REPLAY_STORE_URL "https://dynamodb.us-east-1.amazonaws.com/"
#define BR_REPLAY_GAME_LINKS "https://www.bikerace.me"
#define BR_REPLAY_PLUS_LINKS "https://me.breaddevv.com"
#endif
#define USERS_TABLE "bikerace_users_prod"
#define MATCHES_TABLE "bikerace_game_sessions_prod"
#define RECORDS_TABLE "bikerace_single_player_best_times_prod"
#define RECORD_GHOST "frames" /* the attribute with a record's ghost; a candidate with it is a record, not a match */
#define MAX_RECORD_PAGES 20

#define MAX_DOWNLOAD (32u << 20)
#define MAX_GHOST_TEXT (4u << 20) /* a ghost's samples, unpacked */
#define MAX_SAMPLES 36000         /* an hour */
#define MATCHES_PER_READ 30       /* as the game asks for them */
#define MAX_MATCHES 6000
#define ID_MAX 80
#define MAX_LINKS 1000     /* in one link file */
#define MAX_LINK_FILES 24
#define GHOSTS_PER_READ 25

/* ---- the recording -------------------------------------------------------------- */

void br_replay_free(br_replay *r) {
  free(r->sample);
  memset(r, 0, sizeof(*r));
}

/* The next line of [*p, end), without its line break; false at the end. */
static bool next_line(const char **p, const char *end, char *out, size_t size) {
  if (*p >= end) return false;
  const char *nl = (const char *)memchr(*p, '\n', (size_t)(end - *p));
  const char *stop = nl ? nl : end;
  size_t n = (size_t)(stop - *p);
  if (n >= size) n = size - 1;
  memcpy(out, *p, n);
  while (n && out[n - 1] == '\r') --n;
  out[n] = 0;
  *p = nl ? nl + 1 : end;
  return true;
}

static double sample_step(const double a[3], const double b[3]) {
  return fabs(a[0] - b[0]) + fabs(a[1] - b[1]) + fabs(a[2] - b[2]);
}

bool br_replay_parse(br_replay *out, const void *data, size_t size, char *error, size_t error_size) {
  memset(out, 0, sizeof(*out));
  const char *p = (const char *)data, *end = p + size;
  char line[256];
  int count = 0;
  if (!data || !next_line(&p, end, line, sizeof(line)) || strcmp(line, "brreplay 1") != 0) {
    snprintf(error, error_size, "not a Bike Race replay");
    return false;
  }
  while (count == 0 && next_line(&p, end, line, sizeof(line))) {
    if (strncmp(line, "player ", 7) == 0) snprintf(out->player, sizeof(out->player), "%.63s", line + 7);
    else if (strncmp(line, "world ", 6) == 0) out->world = atoi(line + 6);
    else if (strncmp(line, "level ", 6) == 0) out->level = atoi(line + 6);
    else if (strncmp(line, "bike ", 5) == 0) out->bike = atoi(line + 5);
    else if (strncmp(line, "time ", 5) == 0) out->time = strtof(line + 5, NULL);
    else if (strncmp(line, "samples ", 8) == 0 && (count = atoi(line + 8)) <= 0) break;
  }
  if (count < 2 || count > MAX_SAMPLES || !(out->time > 0.f) || out->time > MAX_SAMPLES / 10.f) {
    snprintf(error, error_size, "the replay is empty or damaged");
    return false;
  }
  out->sample = malloc((size_t)count * sizeof(*out->sample));
  if (!out->sample) {
    snprintf(error, error_size, "out of memory");
    return false;
  }
  int n = 0;
  while (n < count && next_line(&p, end, line, sizeof(line))) {
    long long v[3];
    if (sscanf(line, "%lld %lld %lld", &v[0], &v[1], &v[2]) != 3) break;
    for (int i = 0; i < 3; ++i) out->sample[n][i] = (double)v[i] / 100.0;
    /* the angle comes wrapped to +-pi: keep it continuous, so a flip does not spin back */
    if (n) {
      const double before = out->sample[n - 1][2];
      out->sample[n][2] = before + remainder(out->sample[n][2] - before, 6.283185307179586);
    }
    ++n;
  }
  if (n != count) {
    snprintf(error, error_size, "the replay is cut short");
    br_replay_free(out);
    return false;
  }
  /* The game's rule for the end (qb.x): the sample after the last whole tenth is where the finish was
   * crossed, when it follows on from the ones before; anything later is left out. */
  const int whole = (int)(out->time * 10.f);
  if (whole + 1 < n) {
    n = whole + 1;
    if (whole > 3) {
      double run = 0.0;
      for (int i = 0; i < 3; ++i) run += sample_step(out->sample[whole - i], out->sample[whole - i - 1]);
      if (sample_step(out->sample[whole + 1], out->sample[whole]) <= run) n = whole + 2;
    }
  }
  out->count = n;
  /* the race clock starts with the first physics step, so a time t ends on tick 60 t + 1 */
  out->last_tick = (int32_t)lround((double)out->time * 60.0) + 1;
  return true;
}

/* The tick sample k was taken on: every sixth, but the finish's own for the one that marks it. */
static double sample_tick(const br_replay *r, int k) {
  const double tick = 6.0 * k, finish = (double)r->time * 60.0 + 1.0;
  return tick > finish ? finish : tick;
}

void br_replay_pose(const br_replay *r, double tick, double out[3]) {
  const int last = r->count - 1;
  if (tick <= 0.0 || last < 1 || tick >= sample_tick(r, last)) {
    memcpy(out, r->sample[tick <= 0.0 || last < 1 ? 0 : last], sizeof(r->sample[0]));
    return;
  }
  int k = (int)(tick / 6.0);
  if (k > last - 1) k = last - 1;
  const double t0 = sample_tick(r, k), t1 = sample_tick(r, k + 1), h = t1 - t0;
  if (h <= 0.0) {
    memcpy(out, r->sample[k + 1], sizeof(r->sample[0]));
    return;
  }
  /* A cubic through the samples, its slope at each the one between that sample's neighbours. */
  const int a = k > 0 ? k - 1 : k, d = k + 2 <= last ? k + 2 : k + 1;
  const double u = (tick - t0) / h, u2 = u * u, u3 = u2 * u;
  const double ta = sample_tick(r, a), td = sample_tick(r, d);
  for (int i = 0; i < 3; ++i) {
    const double p0 = r->sample[k][i], p1 = r->sample[k + 1][i];
    const double m0 = (p1 - r->sample[a][i]) / (t1 - ta) * h, m1 = (r->sample[d][i] - p0) / (td - t0) * h;
    out[i] = (2 * u3 - 3 * u2 + 1) * p0 + (u3 - 2 * u2 + u) * m0 + (-2 * u3 + 3 * u2) * p1 + (u3 - u2) * m1;
  }
}

void br_replay_sample(const br_replay *r, double tick, double out[3]) {
  int k = tick > 0.0 ? (int)(tick / 6.0) : 0;
  if (k > r->count - 1) k = r->count - 1;
  if (k + 1 < r->count && sample_tick(r, k + 1) <= tick) ++k; /* the finish's sample, off the sixths */
  memcpy(out, r->sample[k], sizeof(r->sample[0]));
}

/* ---- a growing text ---------------------------------------------------------------- */

typedef struct text {
  char *data;
  size_t size, room;
  bool failed;
} text;

static void text_add(text *t, const void *data, size_t n) {
  if (t->failed) return;
  if (t->size + n + 1 > t->room) {
    const size_t room = (t->size + n + 1) * 2;
    char *grown = room > 2u * MAX_DOWNLOAD ? NULL : (char *)realloc(t->data, room);
    if (!grown) {
      t->failed = true;
      return;
    }
    t->data = grown;
    t->room = room;
  }
  memcpy(t->data + t->size, data, n);
  t->size += n;
  t->data[t->size] = 0;
}

static void text_str(text *t, const char *s) { text_add(t, s, strlen(s)); }

static void text_free(text *t) {
  free(t->data);
  memset(t, 0, sizeof(*t));
}

/* ---- JSON, as much as the store's answers need ----------------------------------------- */

static const char *js_space(const char *p) {
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') ++p;
  return p;
}

/* Past the string at p (its opening quote), or NULL. */
static const char *js_skip_string(const char *p) {
  for (++p; *p; ++p) {
    if (*p == '"') return p + 1;
    if (*p == '\\' && !*++p) return NULL;
  }
  return NULL;
}

/* Past the value at p, or NULL. */
static const char *js_skip(const char *p) {
  p = js_space(p);
  if (*p == '"') return js_skip_string(p);
  if (*p == '{' || *p == '[') {
    int depth = 0;
    while (*p) {
      if (*p == '"') {
        p = js_skip_string(p);
        if (!p) return NULL;
        continue;
      }
      if (*p == '{' || *p == '[') ++depth;
      if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
      ++p;
    }
    return NULL;
  }
  const char *start = p;
  while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) ++p;
  return p > start ? p : NULL;
}

/* The value of `key` in the object at p, or NULL. */
static const char *js_get(const char *p, const char *key) {
  if (!p) return NULL;
  p = js_space(p);
  if (*p != '{') return NULL;
  const size_t n = strlen(key);
  p = js_space(p + 1);
  while (*p == '"') {
    const char *name = p + 1, *after = js_skip_string(p);
    if (!after) return NULL;
    const bool match = (size_t)(after - 1 - name) == n && memcmp(name, key, n) == 0;
    p = js_space(after);
    if (*p != ':') return NULL;
    p = js_space(p + 1);
    if (match) return p;
    p = js_skip(p);
    if (!p) return NULL;
    p = js_space(p);
    if (*p == ',') p = js_space(p + 1);
  }
  return NULL;
}

/* The first element of the array at p, and the one after an element; NULL when there is none. */
static const char *js_first(const char *p) {
  if (!p || *(p = js_space(p)) != '[') return NULL;
  p = js_space(p + 1);
  return *p == ']' || !*p ? NULL : p;
}
static const char *js_next(const char *p) {
  p = js_skip(p);
  if (!p || *(p = js_space(p)) != ',') return NULL;
  return js_space(p + 1);
}

static int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  c = (char)tolower((unsigned char)c);
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* The next character of the string p is inside of, as a code point (UTF-16 halves on their own);
 * -1 at the closing quote or a broken string. */
static long js_char(const char **pp) {
  const unsigned char *p = (const unsigned char *)*pp;
  long c = *p;
  if (c == 0 || c == '"') return -1;
  ++p;
  if (c == '\\') {
    c = *p;
    if (!c) return -1;
    ++p;
    if (c == 'n') c = '\n';
    else if (c == 't') c = '\t';
    else if (c == 'r') c = '\r';
    else if (c == 'b') c = '\b';
    else if (c == 'f') c = '\f';
    else if (c == 'u') {
      c = 0;
      for (int i = 0; i < 4; ++i, ++p) {
        const int d = hex_digit((char)*p);
        if (d < 0) return -1;
        c = c * 16 + d;
      }
    }
  } else if (c >= 0xC0) {
    const int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
    c &= 0x3F >> more;
    for (int i = 0; i < more && (*p & 0xC0) == 0x80; ++i) c = c << 6 | (*p++ & 0x3F);
  }
  *pp = (const char *)p;
  return c;
}

/* The string at p as UTF-8 text on one line, cut to fit. */
static bool js_text(const char *p, char *out, size_t size) {
  size_t n = 0;
  out[0] = 0;
  if (!p || *(p = js_space(p)) != '"') return false;
  ++p;
  for (long c; (c = js_char(&p)) >= 0;) {
    if (c >= 0xD800 && c < 0xDC00 && p[0] == '\\' && p[1] == 'u') {
      const char *q = p;
      const long low = js_char(&q);
      if (low >= 0xDC00 && low < 0xE000) {
        c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
        p = q;
      }
    }
    if (c < 0x20) c = ' ';
    if (c >= 0xD800 && c < 0xE000) c = '?';
    char b[4];
    size_t len;
    if (c < 0x80) b[0] = (char)c, len = 1;
    else if (c < 0x800) b[0] = (char)(0xC0 | c >> 6), b[1] = (char)(0x80 | (c & 0x3F)), len = 2;
    else if (c < 0x10000)
      b[0] = (char)(0xE0 | c >> 12), b[1] = (char)(0x80 | (c >> 6 & 0x3F)), b[2] = (char)(0x80 | (c & 0x3F)), len = 3;
    else
      b[0] = (char)(0xF0 | (c >> 18 & 7)), b[1] = (char)(0x80 | (c >> 12 & 0x3F)), b[2] = (char)(0x80 | (c >> 6 & 0x3F)),
      b[3] = (char)(0x80 | (c & 0x3F)), len = 4;
    if (n + len >= size) break;
    memcpy(out + n, b, len);
    n += len;
  }
  out[n] = 0;
  return true;
}

/* The string at p as bytes, one per character: the game keeps gzip data as Latin-1 text. */
static uint8_t *js_bytes(const char *p, size_t *size) {
  if (!p || *(p = js_space(p)) != '"') return NULL;
  const char *after = js_skip_string(p);
  uint8_t *out = after ? (uint8_t *)malloc((size_t)(after - p)) : NULL;
  if (!out) return NULL;
  size_t n = 0;
  ++p;
  for (long c; (c = js_char(&p)) >= 0;) {
    if (c > 0xFF) {
      free(out);
      return NULL;
    }
    out[n++] = (uint8_t)c;
  }
  *size = n;
  return out;
}

/* A stored attribute: {"<name>": {"<type>": value}}. */
static const char *attribute(const char *item, const char *name, const char *type) { return js_get(js_get(item, name), type); }

/* (a number is text too: {"N":"6.65"}; older and iOS records have their time and bike that way) */
static bool attribute_text(const char *item, const char *name, char *out, size_t size) {
  out[0] = 0;
  const char *value = attribute(item, name, "S");
  return js_text(value ? value : attribute(item, name, "N"), out, size);
}

static int attribute_int(const char *item, const char *name) {
  char v[32];
  return attribute_text(item, name, v, sizeof(v)) && v[0] ? atoi(v) : -1;
}

/* ---- the token service's cryptography ----------------------------------------------------- */

typedef struct sha256 {
  uint32_t h[8];
  uint8_t block[64];
  size_t fill;
  uint64_t total;
} sha256;

static uint32_t ror(uint32_t x, int n) { return x >> n | x << (32 - n); }

static void sha256_block(sha256 *s, const uint8_t *p) {
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
      0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
      0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
      0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
      0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
      0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t w[64], v[8];
  for (int i = 0; i < 16; ++i) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; ++i)
    w[i] = w[i - 16] + (ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] + (ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ w[i - 2] >> 10);
  memcpy(v, s->h, sizeof(v));
  for (int i = 0; i < 64; ++i) {
    const uint32_t a = v[7] + (ror(v[4], 6) ^ ror(v[4], 11) ^ ror(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
    const uint32_t b = (ror(v[0], 2) ^ ror(v[0], 13) ^ ror(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
    memmove(v + 1, v, 7 * sizeof(v[0]));
    v[4] += a;
    v[0] = a + b;
  }
  for (int i = 0; i < 8; ++i) s->h[i] += v[i];
}

static void sha256_start(sha256 *s) {
  static const uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memset(s, 0, sizeof(*s));
  memcpy(s->h, h, sizeof(h));
}

static void sha256_add(sha256 *s, const void *data, size_t n) {
  const uint8_t *p = (const uint8_t *)data;
  s->total += n;
  while (n--) {
    s->block[s->fill++] = *p++;
    if (s->fill == 64) {
      sha256_block(s, s->block);
      s->fill = 0;
    }
  }
}

static void sha256_end(sha256 *s, uint8_t out[32]) {
  const uint64_t bits = s->total * 8;
  uint8_t tail[72] = {0x80};
  const size_t pad = (s->fill < 56 ? 56 : 120) - s->fill;
  for (int i = 0; i < 8; ++i) tail[pad + (size_t)i] = (uint8_t)(bits >> (56 - 8 * i));
  sha256_add(s, tail, pad + 8);
  for (int i = 0; i < 32; ++i) out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

static void hmac_sha256(const char *key, const char *message, uint8_t out[32]) {
  uint8_t in[64] = {0}, over[64];
  const size_t n = strlen(key);
  memcpy(in, key, n < 64 ? n : 64); /* (the service's keys are 32 characters) */
  for (int i = 0; i < 64; ++i) over[i] = in[i] ^ 0x5c, in[i] ^= 0x36;
  sha256 s;
  sha256_start(&s);
  sha256_add(&s, in, 64);
  sha256_add(&s, message, strlen(message));
  sha256_end(&s, out);
  sha256_start(&s);
  sha256_add(&s, over, 64);
  sha256_add(&s, out, 32);
  sha256_end(&s, out);
}

static uint8_t gf_mul(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  for (; b; b >>= 1, a = (uint8_t)(a << 1 ^ (a & 0x80 ? 0x1b : 0)))
    if (b & 1) r ^= a;
  return r;
}

/* AES-128 CBC with PKCS#5 padding, in place; the plain size, or 0 when it does not decrypt. */
static size_t aes128_cbc_decrypt(const uint8_t key[16], const uint8_t iv[16], uint8_t *data, size_t size) {
  if (size == 0 || size % 16) return 0;
  uint8_t box[256], inverse[256];
  for (int x = 0; x < 256; ++x) {
    uint8_t v = 0;
    if (x) { /* x^254 is its inverse in the field */
      v = 1;
      for (int i = 0; i < 254; ++i) v = gf_mul(v, (uint8_t)x);
    }
    uint8_t s = 0x63;
    for (int i = 0; i < 5; ++i) s ^= (uint8_t)(v << i | v >> (8 - i));
    box[x] = s;
    inverse[s] = (uint8_t)x;
  }
  uint8_t round[176];
  memcpy(round, key, 16);
  uint8_t rcon = 1;
  for (int i = 16; i < 176; i += 4) {
    uint8_t t[4];
    memcpy(t, round + i - 4, 4);
    if (i % 16 == 0) {
      const uint8_t first = t[0];
      t[0] = box[t[1]] ^ rcon, t[1] = box[t[2]], t[2] = box[t[3]], t[3] = box[first];
      rcon = gf_mul(rcon, 2);
    }
    for (int j = 0; j < 4; ++j) round[i + j] = round[i + j - 16] ^ t[j];
  }
  uint8_t before[16];
  memcpy(before, iv, 16);
  for (size_t off = 0; off < size; off += 16) {
    uint8_t s[16], cipher[16];
    memcpy(cipher, data + off, 16);
    for (int i = 0; i < 16; ++i) s[i] = cipher[i] ^ round[160 + i];
    for (int r = 9; r >= 0; --r) {
      uint8_t t[16];
      for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) t[(c + row) % 4 * 4 + row] = inverse[s[c * 4 + row]];
      for (int i = 0; i < 16; ++i) s[i] = t[i] ^ round[r * 16 + i];
      if (r == 0) break;
      for (int c = 0; c < 4; ++c) {
        uint8_t m[4];
        memcpy(m, s + c * 4, 4);
        for (int row = 0; row < 4; ++row)
          s[c * 4 + row] = gf_mul(m[row], 14) ^ gf_mul(m[(row + 1) % 4], 11) ^ gf_mul(m[(row + 2) % 4], 13) ^ gf_mul(m[(row + 3) % 4], 9);
      }
    }
    for (int i = 0; i < 16; ++i) data[off + (size_t)i] = s[i] ^ before[i];
    memcpy(before, cipher, 16);
  }
  const uint8_t pad = data[size - 1];
  if (pad < 1 || pad > 16) return 0;
  for (size_t i = size - pad; i < size; ++i)
    if (data[i] != pad) return 0;
  return size - pad;
}

static const char kBase64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void base64_encode(const uint8_t *in, size_t n, char *out) {
  for (size_t i = 0; i < n; i += 3) {
    const uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0u);
    *out++ = kBase64[v >> 18];
    *out++ = kBase64[v >> 12 & 63];
    *out++ = i + 1 < n ? kBase64[v >> 6 & 63] : '=';
    *out++ = i + 2 < n ? kBase64[v & 63] : '=';
  }
  *out = 0;
}

/* In place; the decoded size, stopping at the first byte that is not base64. */
static size_t base64_decode(uint8_t *data, size_t n) {
  size_t out = 0;
  uint32_t v = 0;
  int bits = 0;
  for (size_t i = 0; i < n; ++i) {
    if (isspace(data[i])) continue;
    const char *at = data[i] ? strchr(kBase64, data[i]) : NULL;
    if (!at) break;
    v = v << 6 | (uint32_t)(at - kBase64);
    bits += 6;
    if (bits >= 8) data[out++] = (uint8_t)(v >> (bits -= 8));
  }
  return out;
}

/* ---- the search ------------------------------------------------------------------------- */

enum { JOB_RUNNING, JOB_DONE, JOB_ABANDONED };
enum { STAGE_LINK, STAGE_CONNECT, STAGE_MATCHES, STAGE_GHOST };

/* What a job does: find and download one run, list every run of the player, download a listed one, or save
 * the ghosts of every listed run. */
enum { JOB_FIND, JOB_LIST, JOB_FETCH, JOB_SAVE };
#define RUN_CANDIDATES 4

/* A ride that counts, and where its ghost is. */
typedef struct candidate {
  char match[2 * ID_MAX + 2]; /* of a record: <player id>/<record id> */
  char ghost[8]; /* the attribute that holds it */
  char player[64];
  float time;
} candidate;

/* The player's runs on a level with a bike: more than the fastest, as its ghost may be missing. */
typedef struct run {
  int world, level, bike;
  candidate best[RUN_CANDIDATES]; /* fastest first */
  int count;
} run;

typedef struct job {
  int kind;
  atomic_int state;
  atomic_int stage, matches; /* for the window */
  char link[2048];
  char player[64]; /* the link's name for them */
  run run;         /* the level and bike wanted, and what was found of them */
  int64_t bike_code;
  bool other_bike, unfinished; /* what else there was on the level, to say so */
  char level_name[96], bike_name[96];
  char device_file[1024];
  char saved[1024]; /* where the link's runs are saved, without the extension */
  CURL *curl;
  /* the result, once JOB_DONE */
  bool ok;
  char message[320];
  char name[128];
  text recording;
  run *runs; /* JOB_LIST */
  int run_count, run_room;
} job;

/* Temporary credentials; only the search thread touches them, and only one search runs at a time. */
static struct {
  char access[256], secret[256], session[4096];
  double expires; /* seconds since 1970 */
} g_token;
static atomic_flag g_searching = ATOMIC_FLAG_INIT; /* an abandoned search may still be winding down */

static bool stopped(const job *j) { return atomic_load(&j->state) == JOB_ABANDONED; }

static bool fail(job *j, const char *message) {
  snprintf(j->message, sizeof(j->message), "%s", message);
  return false;
}

static size_t receive(void *data, size_t size, size_t n, void *user) {
  text *t = (text *)user;
  if (t->size + size * n > MAX_DOWNLOAD) return 0;
  text_add(t, data, size * n);
  return t->failed ? 0 : size * n;
}

static int transfer_progress(void *user, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
  (void)a, (void)b, (void)c, (void)d;
  return stopped((const job *)user);
}

/* One request on the job's connection. Returns the HTTP status, 0 with j->message when none came. */
static long request(job *j, const char *url, const char *target, const char *body, text *out) {
  CURL *c = j->curl;
  curl_easy_reset(c);
  char why[CURL_ERROR_SIZE] = {0};
  struct curl_slist *headers = NULL;
  curl_easy_setopt(c, CURLOPT_URL, url);
  curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, strncmp(url, "http:", 5) == 0 ? "http" : "https");
  curl_easy_setopt(c, CURLOPT_ERRORBUFFER, why);
  curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, receive);
  curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
  curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, transfer_progress);
  curl_easy_setopt(c, CURLOPT_XFERINFODATA, j);
  curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(c, CURLOPT_TIMEOUT, 40L);
  curl_easy_setopt(c, CURLOPT_USERAGENT, "frametee-bikerace/1.0");
  if (target) { /* a read from the match store, signed with the temporary credentials */
    char line[4200];
    headers = curl_slist_append(headers, "Content-Type: application/x-amz-json-1.0");
    snprintf(line, sizeof(line), "X-Amz-Target: DynamoDB_20120810.%s", target);
    headers = curl_slist_append(headers, line);
    snprintf(line, sizeof(line), "X-Amz-Security-Token: %s", g_token.session);
    headers = curl_slist_append(headers, line);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_AWS_SIGV4, "aws:amz:us-east-1:dynamodb");
    curl_easy_setopt(c, CURLOPT_USERNAME, g_token.access);
    curl_easy_setopt(c, CURLOPT_PASSWORD, g_token.secret);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
  }
  const CURLcode res = curl_easy_perform(c);
  curl_slist_free_all(headers);
  long status = 0;
  if (res == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
  else snprintf(j->message, sizeof(j->message), "No connection: %s.", why[0] ? why : curl_easy_strerror(res));
  return status;
}

/* --- links --- */

static void percent_decode(char *s) {
  char *out = s;
  for (; *s; ++s) {
    int a, b;
    if (*s == '%' && (a = hex_digit(s[1])) >= 0 && (b = hex_digit(s[2])) >= 0 && (a | b)) {
      *out++ = (char)(a << 4 | b);
      s += 2;
    } else *out++ = *s;
  }
  *out = 0;
}

static bool id_char(char c) { return isalnum((unsigned char)c) || c == '_' || c == '-'; }

/* The player an invite names: "...newgame?id=<id>&name=<name>", in any wrapping. */
static bool link_player(const char *link, char id[ID_MAX + 1], char *name, size_t name_size) {
  id[0] = 0;
  const char *query = strchr(link, '?');
  for (const char *p = query; p; p = strchr(p + 1, '&')) {
    if (strncmp(p + 1, "id=", 3) == 0 && !id[0]) {
      char value[4 * ID_MAX];
      snprintf(value, sizeof(value), "%.*s", (int)strcspn(p + 4, "&# \t\r\n\"'<"), p + 4);
      percent_decode(value);
      const size_t n = strlen(value);
      if (n == 0 || n > ID_MAX) return false;
      for (size_t i = 0; i < n; ++i)
        if (!id_char(value[i])) return false;
      memcpy(id, value, n + 1);
    } else if (strncmp(p + 1, "name=", 5) == 0) {
      char value[256];
      snprintf(value, sizeof(value), "%.*s", (int)strcspn(p + 6, "&#\r\n\"<"), p + 6);
      percent_decode(value);
      for (char *c = value; *c; ++c)
        if (*c == '+' || (unsigned char)*c < 0x20) *c = ' ';
      snprintf(name, name_size, "%s", value);
    }
  }
  return id[0] != 0;
}

/* The site a link belongs to and what follows its host; NULL for any other address. */
static const char *link_site(const char *link, const char **path) {
  static const struct {
    const char *host, *site;
  } kSites[] = {{"www.bikerace.me/", BR_REPLAY_GAME_LINKS}, {"bikerace.me/", BR_REPLAY_GAME_LINKS}, {"me.breaddevv.com/", BR_REPLAY_PLUS_LINKS}};
  const char *scheme = strstr(link, "://");
  const char *host = scheme ? scheme + 3 : link;
  for (size_t i = 0; i < sizeof(kSites) / sizeof(kSites[0]); ++i) {
    const size_t n = strlen(kSites[i].host);
    size_t k = 0;
    while (k < n && tolower((unsigned char)host[k]) == kSites[i].host[k]) ++k;
    if (k < n) continue;
    *path = host + n;
    return kSites[i].site;
  }
  return NULL;
}

static bool find_player(job *j, char id[ID_MAX + 1], char *name, size_t name_size) {
  char *link = j->link;
  while (isspace((unsigned char)*link)) ++link;
  if (link_player(link, id, name, name_size)) return true;
  /* a link shared through another app may arrive escaped as a whole */
  char decoded[sizeof(j->link)];
  snprintf(decoded, sizeof(decoded), "%s", link);
  percent_decode(decoded);
  if (link_player(decoded, id, name, name_size)) return true;

  const char *path = NULL, *site = link_site(link, &path);
  if (!site) return fail(j, "That is not a Bike Race multiplayer link.");
  if (strncmp(path, "play/", 5) == 0) path += 5;
  else if (strncmp(path, "expand/", 7) == 0) path += 7;
  char code[65];
  size_t n = 0;
  while (n < sizeof(code) - 1 && id_char(path[n])) code[n] = path[n], ++n;
  code[n] = 0;
  if (n == 0 || id_char(path[n])) return fail(j, "That is not a Bike Race multiplayer link.");
  char url[256];
  snprintf(url, sizeof(url), "%s/expand/%s", site, code);
  text answer = {0};
  const long status = request(j, url, NULL, NULL, &answer);
  bool ok = false;
  if (status == 200 && answer.data) ok = link_player(answer.data, id, name, name_size);
  char *moved = NULL;
  if (!ok && status >= 300 && status < 400 && curl_easy_getinfo(j->curl, CURLINFO_REDIRECT_URL, &moved) == CURLE_OK && moved)
    ok = link_player(moved, id, name, name_size);
  text_free(&answer);
  if (ok) return true;
  if (status == 0) return false;
  return fail(j, "The link's server does not know this link. Try the full invite link.");
}

/* --- credentials --- */

static bool random_hex(char out[33]) {
  uint8_t bytes[16];
#ifdef _WIN32
  typedef BOOLEAN(APIENTRY * random_fn)(PVOID, ULONG); /* RtlGenRandom */
  HMODULE lib = LoadLibraryA("advapi32.dll");
  random_fn fill = lib ? (random_fn)(void (*)(void))GetProcAddress(lib, "SystemFunction036") : NULL;
  const bool ok = fill && fill(bytes, sizeof(bytes));
  if (lib) FreeLibrary(lib);
#else
  FILE *f = fopen("/dev/urandom", "rb");
  const bool ok = f && fread(bytes, 1, sizeof(bytes), f) == sizeof(bytes);
  if (f) fclose(f);
#endif
  for (int i = 0; ok && i < 16; ++i) snprintf(out + 2 * i, 3, "%02x", bytes[i]);
  return ok;
}

static bool is_hex32(const char *s) {
  for (int i = 0; i < 32; ++i)
    if (hex_digit(s[i]) < 0) return false;
  return s[32] == 0;
}

/* What follows `name` between quotes: accessKey: "..." */
static bool token_field(const char *t, const char *name, char *out, size_t size) {
  const char *p = strstr(t, name);
  p = p ? strchr(p, '"') : NULL;
  const char *end = p ? strchr(p + 1, '"') : NULL;
  if (!end || (size_t)(end - p) > size) return false;
  memcpy(out, p + 1, (size_t)(end - p - 1));
  out[end - p - 1] = 0;
  return out[0] != 0;
}

static bool ask_token(job *j, const char *uid, const char *key) {
  struct timespec now;
  timespec_get(&now, TIME_UTC);
  const time_t seconds = now.tv_sec;
  struct tm utc;
#ifdef _WIN32
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  char date[32], stamp[48], signature[64], url[512];
  strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &utc);
  snprintf(stamp, sizeof(stamp), "%s.%03dZ", date, (int)(now.tv_nsec / 1000000));
  uint8_t mac[32];
  hmac_sha256(key, stamp, mac);
  base64_encode(mac, 32, signature);
  char *stamp_part = curl_easy_escape(j->curl, stamp, 0), *signature_part = curl_easy_escape(j->curl, signature, 0);
  snprintf(url, sizeof(url), BR_REPLAY_TOKEN_URL "/gettoken?uid=%s&timestamp=%s&signature=%s", uid, stamp_part ? stamp_part : "",
           signature_part ? signature_part : "");
  curl_free(stamp_part);
  curl_free(signature_part);
  text answer = {0};
  bool ok = false;
  if (request(j, url, NULL, NULL, &answer) == 200 && answer.data) {
    /* base64 of the IV and the AES text; the key is the device's */
    uint8_t *data = (uint8_t *)answer.data, raw_key[16];
    for (int i = 0; i < 16; ++i) raw_key[i] = (uint8_t)(hex_digit(key[2 * i]) << 4 | hex_digit(key[2 * i + 1]));
    const size_t n = base64_decode(data, answer.size);
    const size_t plain = n > 16 ? aes128_cbc_decrypt(raw_key, data, data + 16, n - 16) : 0;
    if (plain) {
      char *t = (char *)data + 16, expires[32];
      t[plain] = 0;
      ok = token_field(t, "accessKey", g_token.access, sizeof(g_token.access)) &&
           token_field(t, "secretKey", g_token.secret, sizeof(g_token.secret)) &&
           token_field(t, "securityToken", g_token.session, sizeof(g_token.session)) && token_field(t, "expirationDate", expires, sizeof(expires));
      g_token.expires = ok ? strtod(expires, NULL) / 1000.0 : 0.0;
    }
  }
  text_free(&answer);
  return ok;
}

/* Credentials good for a while yet. The device id is random and made once, as the game does. */
static bool connect_store(job *j) {
  if (g_token.expires > (double)time(NULL) + 900.0) return true;
  char uid[33] = "", key[33] = "";
  FILE *f = fopen(j->device_file, "r");
  if (f) {
    if (fscanf(f, "%32s %32s", uid, key) != 2) uid[0] = 0;
    fclose(f);
  }
  if (is_hex32(uid) && is_hex32(key) && ask_token(j, uid, key)) return true;
  if (stopped(j)) return false;
  if (!random_hex(uid) || !random_hex(key)) return fail(j, "Could not make a device id.");
  char url[256];
  snprintf(url, sizeof(url), BR_REPLAY_TOKEN_URL "/registerdevice?uid=%s&key=%s", uid, key);
  text answer = {0};
  const long status = request(j, url, NULL, NULL, &answer);
  text_free(&answer);
  if (status == 0) return false;
  if (status != 200 || !ask_token(j, uid, key)) return fail(j, "Bike Race's servers did not let FrameTee in. Try again later.");
  if ((f = fopen(j->device_file, "w"))) {
    fprintf(f, "%s %s\n", uid, key);
    fclose(f);
  }
  return true;
}

/* --- the match store --- */

static void pause_ms(int ms) {
#ifdef _WIN32
  Sleep((DWORD)ms);
#else
  usleep((useconds_t)ms * 1000);
#endif
}

static bool store_read(job *j, const char *target, const char *body, text *out) {
  for (int attempt = 0;; ++attempt) {
    text_free(out);
    const long status = request(j, BR_REPLAY_STORE_URL, target, body, out);
    if (status == 200 && out->data) return true;
    if (status == 0) return false;
    /* told to slow down, or a hiccup on their side */
    const bool again = status >= 500 || (out->data && (strstr(out->data, "Throughput") || strstr(out->data, "Throttling")));
    if (!again || attempt >= 3 || stopped(j)) {
      if (!again) g_token.expires = 0.0; /* perhaps the credentials: get new ones next time */
      /* {"__type":"...#AccessDeniedException",...} */
      char type[128] = "", *reason = type;
      if (out->data) js_text(js_get(out->data, "__type"), type, sizeof(type));
      if (strchr(type, '#')) reason = strchr(type, '#') + 1;
      snprintf(j->message, sizeof(j->message), "Bike Race's match server refused the request (HTTP %ld%s%s).", status, reason[0] ? ", " : "", reason);
      return false;
    }
    pause_ms(300 << attempt);
  }
}

/* A row's key: its id, and the MD5 of the id in lower case. */
static void add_key(text *t, const char *id) {
  char lower[2 * ID_MAX + 2], hash[33];
  size_t n = 0;
  for (; id[n] && n + 1 < sizeof(lower); ++n) lower[n] = (char)tolower((unsigned char)id[n]);
  lower[n] = 0;
  uint8_t digest[16];
  br_md5((const uint8_t *)lower, n, digest);
  for (int i = 0; i < 16; ++i) snprintf(hash + 2 * i, 3, "%02X", digest[i]);
  text_str(t, "{\"id\":{\"S\":\"");
  text_str(t, id);
  text_str(t, "\"},\"md5\":{\"S\":\"");
  text_str(t, hash);
  text_str(t, "\"}}");
}

static bool all_digits(const char *s) {
  for (; *s; ++s)
    if (!isdigit((unsigned char)*s)) return false;
  return true;
}

/* GameSession.buildId: two numbers with the smaller first, anything else with the greater text first. */
static void match_id(const char *a, const char *b, char *out, size_t size) {
  bool a_first;
  if (all_digits(a) && all_digits(b)) {
    const char *x = a, *y = b;
    while (*x == '0' && x[1]) ++x;
    while (*y == '0' && y[1]) ++y;
    const size_t nx = strlen(x), ny = strlen(y);
    a_first = nx != ny ? nx < ny : strcmp(x, y) < 0;
  } else a_first = strcmp(a, b) > 0;
  snprintf(out, size, "%s_%s", a_first ? a : b, a_first ? b : a);
}

/* Keeps the fastest runs, fastest first. */
static void keep_best(run *r, const candidate *c) {
  int at = r->count;
  while (at > 0 && r->best[at - 1].time > c->time) --at;
  if (at >= RUN_CANDIDATES) return;
  if (r->count < RUN_CANDIDATES) ++r->count;
  memmove(&r->best[at + 1], &r->best[at], (size_t)(r->count - at - 1) * sizeof(*c));
  r->best[at] = *c;
}

/* The listed run of a level and bike, added when new; NULL when out of memory. */
static run *listed_run(job *j, int world, int level, int bike) {
  for (int i = 0; i < j->run_count; ++i)
    if (j->runs[i].world == world && j->runs[i].level == level && j->runs[i].bike == bike) return &j->runs[i];
  if (j->run_count == j->run_room) {
    const int room = j->run_room ? 2 * j->run_room : 64;
    run *grown = (run *)realloc(j->runs, (size_t)room * sizeof(run));
    if (!grown) return NULL;
    j->runs = grown;
    j->run_room = room;
  }
  run *r = &j->runs[j->run_count++];
  *r = (run){.world = world, .level = level, .bike = bike};
  return r;
}

/* One race of a match: `turn` is "ct" (being played) or "lt" (the one before). Whoever started the
 * race is its creator; the other player is the opponent. */
static void check_race(job *j, const char *item, const char *turn, const char *id) {
  char key[8], creator[ID_MAX + 1], time_text[32], other[ID_MAX + 1];
  /* the player's name, from their side of the match (a link to watch a record has none) */
  attribute_text(item, "cru", other, sizeof(other));
  const char *side = strcmp(other, id) == 0 ? "cna" : "ona";
  if (!j->player[0]) attribute_text(item, side, j->player, sizeof(j->player));
#define KEY(rest) (snprintf(key, sizeof(key), "%s%s", turn, rest), key)
  const int world = attribute_int(item, KEY("w")), level = attribute_int(item, KEY("l"));
  if (j->kind == JOB_LIST ? world < 1 || level < 1 : world != j->run.world || level != j->run.level) return;
  if (!attribute_text(item, KEY("cid"), creator, sizeof(creator))) return;
  const bool started = strcmp(creator, id) == 0;
  if (!attribute_text(item, KEY(started ? "ct" : "ot"), time_text, sizeof(time_text))) return; /* not ridden yet */
  const int bike = attribute_int(item, KEY(started ? "cm" : "om"));
  if (j->kind == JOB_LIST ? bike < 0 : bike != j->run.bike) {
    j->other_bike = true;
    return;
  }
  candidate c = {0};
  c.time = strtof(time_text, NULL);
  if (!(c.time > 0.f)) { /* a crash */
    j->unfinished = true;
    return;
  }
  snprintf(c.ghost, sizeof(c.ghost), "%s", KEY(started ? "cd" : "od"));
#undef KEY
  if (!attribute_text(item, "id", c.match, sizeof(c.match))) return;
  attribute_text(item, side, c.player, sizeof(c.player));
  if (!c.player[0]) snprintf(c.player, sizeof(c.player), "%s", j->player[0] ? j->player : "Player");
  run *r = j->kind == JOB_LIST ? listed_run(j, world, level, bike) : &j->run;
  if (r) keep_best(r, &c);
}

/* Reads up to MATCHES_PER_READ matches, without their ghosts. */
static bool read_matches(job *j, const char *id, const char *keys) {
  text body = {0}, answer = {0};
  text_str(&body, "{\"RequestItems\":{\"" MATCHES_TABLE "\":{\"ProjectionExpression\":\"id,cru,cna,ona,"
                  "ctw,ctl,ctcid,ctcm,ctom,ctct,ctot,ltw,ltl,ltcid,ltcm,ltom,ltct,ltot\",\"Keys\":[");
  text_str(&body, keys);
  text_str(&body, "]}}}");
  bool ok = false;
  for (int attempt = 0; !body.failed && store_read(j, "BatchGetItem", body.data, &answer); ++attempt) {
    ok = true;
    for (const char *item = js_first(js_get(js_get(answer.data, "Responses"), MATCHES_TABLE)); item; item = js_next(item)) {
      check_race(j, item, "ct", id);
      check_race(j, item, "lt", id);
      atomic_fetch_add(&j->matches, 1);
    }
    /* what it had no room for comes back as the request to make next */
    const char *left = js_get(answer.data, "UnprocessedKeys");
    const char *left_end = left ? js_skip(left) : NULL;
    if (!left_end || !js_get(left, MATCHES_TABLE) || attempt >= 5 || stopped(j)) break;
    text_free(&body);
    text_str(&body, "{\"RequestItems\":");
    text_add(&body, left, (size_t)(left_end - left));
    text_str(&body, "}");
    ok = false;
    pause_ms(200 << attempt);
  }
  text_free(&body);
  text_free(&answer);
  return ok;
}

/* Adds the player's single player records: of j->run's level, or of every level of the game. */
static bool read_records(job *j, const char *id) {
  text body = {0}, answer = {0}, from = {0};
  bool ok = false;
  char level[64] = "";
  if (j->kind != JOB_LIST) snprintf(level, sizeof(level), ",\":l\":{\"S\":\"%d_%d\"}", j->run.world, j->run.level);
  for (int page = 0; page < MAX_RECORD_PAGES; ++page) {
    text_free(&body);
    text_str(&body, "{\"TableName\":\"" RECORDS_TABLE "\",\"ProjectionExpression\":\"best_time_id,bike,#t\","
                    "\"ExpressionAttributeNames\":{\"#t\":\"time\"},\"FilterExpression\":\"attribute_exists(" RECORD_GHOST ")\","
                    "\"KeyConditionExpression\":\"player_id = :p");
    if (level[0]) text_str(&body, " AND begins_with(best_time_id, :l)");
    text_str(&body, "\",\"ExpressionAttributeValues\":{\":p\":{\"S\":\"");
    text_str(&body, id);
    text_str(&body, "\"}");
    text_str(&body, level);
    text_str(&body, "}");
    if (from.data) {
      text_str(&body, ",\"ExclusiveStartKey\":");
      text_add(&body, from.data, from.size);
    }
    text_str(&body, "}");
    if (body.failed || !store_read(j, "Query", body.data, &answer)) break;
    for (const char *item = js_first(js_get(answer.data, "Items")); item; item = js_next(item)) {
      /* <world>_<level>_<kind of bike>, without the kind for the best of all; other names are of user created
       * and event levels */
      char record[64], time_text[32];
      int world, number, kind, at = 0, more = 0;
      if (!attribute_text(item, "best_time_id", record, sizeof(record)) || sscanf(record, "%3d_%3d%n", &world, &number, &at) != 2) continue;
      if (record[at] && (sscanf(record + at, "_%3d%n", &kind, &more) != 1 || record[at + more])) continue;
      if (world < 1 || number < 1 || !attribute_text(item, "time", time_text, sizeof(time_text))) continue;
      const int bike = attribute_int(item, "bike");
      candidate c = {0};
      c.time = strtof(time_text, NULL);
      if (bike < 0 || !(c.time > 0.f)) continue;
      if (j->kind != JOB_LIST && (world != j->run.world || number != j->run.level)) continue;
      if (j->kind != JOB_LIST && bike != j->run.bike) {
        j->other_bike = true;
        continue;
      }
      snprintf(c.match, sizeof(c.match), "%s/%s", id, record);
      snprintf(c.ghost, sizeof(c.ghost), "%s", RECORD_GHOST);
      snprintf(c.player, sizeof(c.player), "%s", j->player[0] ? j->player : "Player");
      run *r = j->kind == JOB_LIST ? listed_run(j, world, number, bike) : &j->run;
      if (r) keep_best(r, &c);
    }
    const char *next = js_get(answer.data, "LastEvaluatedKey"), *next_end = next ? js_skip(next) : NULL;
    text_free(&from);
    if (next_end) text_add(&from, next, (size_t)(next_end - next));
    if (!next_end || from.failed || stopped(j)) {
      ok = !from.failed && !stopped(j);
      break;
    }
  }
  text_free(&body);
  text_free(&answer);
  text_free(&from);
  return ok;
}

/* A stored ghost as "[x,y,angle,...]" text; malloc'd. */
static char *unpack_ghost(uint8_t *data, size_t size) {
  if (size > 2 && data[0] == 'H' && data[1] == '4') size = base64_decode(data, size); /* base64 of a gzip */
  char *out = (char *)malloc(MAX_GHOST_TEXT + 1);
  if (!out) return NULL;
  int n = -1;
  if (size > 0 && data[0] == '[') {
    n = size <= MAX_GHOST_TEXT ? (int)size : -1;
    if (n > 0) memcpy(out, data, size);
  } else if (size > 18 && data[0] == 0x1f && data[1] == 0x8b && data[2] == 8) {
    /* the gzip header, with the optional parts its flags announce */
    size_t at = 10;
    if (data[3] & 4) at += 2u + data[at] + ((size_t)data[at + 1] << 8);
    for (int part = 8; part <= 16; part *= 2)
      if (data[3] & part) {
        while (at < size && data[at]) ++at;
        ++at;
      }
    if (data[3] & 2) at += 2;
    if (at + 8 < size) n = stbi_zlib_decode_noheader_buffer(out, (int)MAX_GHOST_TEXT, (const char *)data + at, (int)(size - at));
  }
  if (n <= 0) {
    free(out);
    return NULL;
  }
  out[n] = 0;
  return out;
}

/* Writes the recording for a run whose ghost is `ghost`; false when it is not one. */
static bool write_recording(job *j, const candidate *c, const char *ghost) {
  int numbers = 0;
  for (const char *v = js_first(ghost); v; v = js_next(v)) ++numbers;
  if (numbers < 6 || numbers % 3 || numbers / 3 > MAX_SAMPLES) return false;
  char line[256];
  snprintf(line, sizeof(line), "brreplay 1\nplayer %s\nworld %d\nlevel %d\nbike %d\ntime %.6f\nsamples %d\n", c->player, j->run.world, j->run.level,
           j->run.bike, (double)c->time, numbers / 3);
  text_free(&j->recording);
  text_str(&j->recording, line);
  int i = 0;
  for (const char *v = js_first(ghost); v; v = js_next(v)) {
    snprintf(line, sizeof(line), "%lld%c", strtoll(v, NULL, 10), ++i % 3 ? ' ' : '\n');
    text_str(&j->recording, line);
  }
  br_replay check;
  if (j->recording.failed || !br_replay_parse(&check, j->recording.data, j->recording.size, line, sizeof(line))) return false;
  br_replay_free(&check);
  return true;
}

static bool find_matches(job *j, const char *id) {
  /* the player's opponents */
  text body = {0}, user = {0}, keys = {0};
  bool ok = false;
  text_str(&body, "{\"TableName\":\"" USERS_TABLE "\",\"ProjectionExpression\":\"ops\",\"Key\":");
  add_key(&body, id);
  text_str(&body, "}");
  if (body.failed || !store_read(j, "GetItem", body.data, &user)) goto done;
  const char *opponent = js_first(attribute(js_get(user.data, "Item"), "ops", "SS")); /* (none before the first match) */
  int in_read = 0, total = 0;
  while (opponent && total < MAX_MATCHES && !stopped(j)) {
    char other[ID_MAX + 1], match[2 * ID_MAX + 2];
    bool valid = js_text(opponent, other, sizeof(other)) && other[0] && strcmp(other, id) != 0;
    for (const char *c = other; valid && *c; ++c) valid = id_char(*c);
    opponent = js_next(opponent);
    if (valid) {
      match_id(id, other, match, sizeof(match));
      if (in_read) text_str(&keys, ",");
      add_key(&keys, match);
      ++in_read;
      ++total;
    }
    if (in_read && (in_read == MATCHES_PER_READ || !opponent)) {
      if (keys.failed || !read_matches(j, id, keys.data)) goto done;
      text_free(&keys);
      in_read = 0;
    }
  }
  ok = !stopped(j);
done:
  text_free(&body);
  text_free(&user);
  text_free(&keys);
  return ok;
}

/* Reads the linked player's matches and records: into j->run, or every run into j->runs. */
static bool find_runs(job *j) {
  char id[ID_MAX + 1];
  atomic_store(&j->stage, STAGE_LINK);
  if (!find_player(j, id, j->player, sizeof(j->player))) return false;
  atomic_store(&j->stage, STAGE_CONNECT);
  if (!connect_store(j)) return false;
  atomic_store(&j->stage, STAGE_MATCHES);
  return find_matches(j, id) && read_records(j, id);
}

/* --- saved runs ---
 * What a link file's links had, so opening it again needs no server. Per link, <saved>.txt has its runs
 * and <saved>.bin their ghosts as the match store has them, one after another:
 *   ghost <match> <attribute> <time> <size>\n<bytes>\n      size 0 when the store has none */
typedef struct saved_ghost {
  char match[2 * ID_MAX + 2];
  char ghost[8];
  float time;
  long at, size;
} saved_ghost;

static FILE *saved_open(const char *saved, const char *extension, const char *mode) {
  char path[1040];
  snprintf(path, sizeof(path), "%s%s", saved, extension);
  return saved[0] ? fopen(path, mode) : NULL;
}

static void save_runs(const char *saved, const run *runs, int count) {
  FILE *f = saved_open(saved, ".txt", "wb");
  if (!f) return;
  for (int i = 0; i < count; ++i) {
    fprintf(f, "run %d %d %d %d\n", runs[i].world, runs[i].level, runs[i].bike, runs[i].count);
    for (int k = 0; k < runs[i].count; ++k) {
      const candidate *c = &runs[i].best[k];
      char player[sizeof(c->player)];
      snprintf(player, sizeof(player), "%s", c->player);
      for (char *p = player; *p; ++p)
        if ((unsigned char)*p < ' ') *p = ' ';
      fprintf(f, "%s %s %.9g %s\n", c->match, c->ghost, (double)c->time, player);
    }
  }
  fclose(f);
}

/* The saved runs, malloc'd; NULL when there are none. */
static run *load_runs(const char *saved, int *count) {
  *count = 0;
  FILE *f = saved_open(saved, ".txt", "rb");
  if (!f) return NULL;
  run *runs = NULL;
  int room = 0, wanted = 0;
  char line[400];
  while (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    run r = {0};
    candidate c = {0};
    int at = 0;
    if (sscanf(line, "run %d %d %d %d", &r.world, &r.level, &r.bike, &wanted) == 4) {
      if (*count == room) {
        room = room ? 2 * room : 64;
        run *grown = (run *)realloc(runs, (size_t)room * sizeof(run));
        if (!grown) break;
        runs = grown;
      }
      runs[(*count)++] = r;
    } else if (*count && sscanf(line, "%161s %7s %f %n", c.match, c.ghost, &c.time, &at) == 3 && at > 0) {
      snprintf(c.player, sizeof(c.player), "%s", line + at);
      keep_best(&runs[*count - 1], &c);
    }
  }
  fclose(f);
  int kept = 0; /* (one cut short has no candidates) */
  for (int i = 0; i < *count; ++i)
    if (runs[i].count) runs[kept++] = runs[i];
  *count = kept;
  if (kept) return runs;
  free(runs);
  return NULL;
}

/* Lists a file of ghosts, malloc'd; *end is where the next one goes, over one that was cut short. */
static saved_ghost *list_ghosts(FILE *f, int *count, long *end) {
  saved_ghost *list = NULL, g;
  int room = 0;
  char line[300];
  *count = 0;
  *end = 0;
  fseek(f, 0, SEEK_END);
  const long size = ftell(f);
  rewind(f);
  while (fgets(line, sizeof(line), f) && sscanf(line, "ghost %161s %7s %f %ld", g.match, g.ghost, &g.time, &g.size) == 4) {
    g.at = ftell(f);
    if (g.size < 0 || g.size >= size - g.at || fseek(f, g.size, SEEK_CUR) || fgetc(f) != '\n') break;
    if (*count == room) {
      room = room ? 2 * room : 64;
      saved_ghost *grown = (saved_ghost *)realloc(list, (size_t)room * sizeof(*list));
      if (!grown) break;
      list = grown;
    }
    list[(*count)++] = g;
    *end = ftell(f);
  }
  return list;
}

static const saved_ghost *find_ghost(const saved_ghost *list, int count, const candidate *c) {
  for (int i = 0; i < count; ++i)
    if (list[i].time == c->time && strcmp(list[i].match, c->match) == 0 && strcmp(list[i].ghost, c->ghost) == 0) return &list[i];
  return NULL;
}

/* A run's saved ghost, malloc'd. False when it is not saved; true with NULL when the store has none. */
static bool load_ghost(const char *saved, const candidate *c, uint8_t **data, size_t *size) {
  *data = NULL;
  *size = 0;
  FILE *f = saved_open(saved, ".bin", "rb");
  if (!f) return false;
  int count;
  long end;
  saved_ghost *list = list_ghosts(f, &count, &end);
  const saved_ghost *g = find_ghost(list, count, c);
  bool found = g != NULL;
  if (g && g->size) {
    *data = (uint8_t *)malloc((size_t)g->size);
    *size = (size_t)g->size;
    found = *data && fseek(f, g->at, SEEK_SET) == 0 && fread(*data, 1, *size, f) == *size;
    if (!found) {
      free(*data);
      *data = NULL;
    }
  }
  free(list);
  fclose(f);
  return found;
}

/* The attribute with the time of a ghost's run: "ctct" for "ctcd", "time" for a record's. */
static const char *ghost_time(const char *ghost, char out[8]) {
  if (strcmp(ghost, RECORD_GHOST) == 0) return "time";
  snprintf(out, 8, "%s", ghost);
  if (out[0]) out[strlen(out) - 1] = 't';
  return out;
}

/* A run's ghost in its match as the store has it, malloc'd; NULL when it is gone, or another race has taken
 * its place since the run was listed. */
static uint8_t *ghost_in(const char *item, const candidate *c, size_t *size) {
  char key[8], time_text[32];
  *size = 0;
  if (!attribute_text(item, ghost_time(c->ghost, key), time_text, sizeof(time_text)) || strtof(time_text, NULL) != c->time) return NULL;
  return js_bytes(attribute(item, c->ghost, "S"), size);
}

/* Downloads the ghosts of the link's saved runs that are not saved yet. */
static bool save_ghosts(job *j) {
  j->runs = load_runs(j->saved, &j->run_count);
  if (!j->runs) return true;
  FILE *f = saved_open(j->saved, ".bin", "r+b");
  if (!f) f = saved_open(j->saved, ".bin", "w+b");
  if (!f) return fail(j, "The replays could not be saved.");
  int have = 0, left = 0;
  long end;
  saved_ghost *list = list_ghosts(f, &have, &end);
  const candidate **wanted = (const candidate **)calloc((size_t)j->run_count, sizeof(*wanted));
  /* (a record stays in the store, so its ghost can wait until it is clicked; a match's is gone two races later) */
  for (int i = 0; wanted && i < j->run_count; ++i)
    if (strcmp(j->runs[i].best[0].ghost, RECORD_GHOST) != 0 && !find_ghost(list, have, &j->runs[i].best[0])) wanted[left++] = &j->runs[i].best[0];
  free(list);
  fseek(f, end, SEEK_SET);
  text body = {0}, answer = {0};
  bool ok = wanted != NULL;
  if (left) {
    ok = connect_store(j);
    atomic_store(&j->stage, STAGE_GHOST);
  }
  for (int idle = 0; ok && left && !stopped(j);) {
    /* the matches of the first few; two runs can be of one match, which a request may only name once */
    const char *match[GHOSTS_PER_READ];
    int matches = 0;
    text_free(&body);
    text_str(&body, "{\"RequestItems\":{\"" MATCHES_TABLE "\":{\"ProjectionExpression\":\"id,ctct,ctot,ltct,ltot,ctcd,ctod,ltcd,ltod\",\"Keys\":[");
    for (int i = 0; i < left && matches < GHOSTS_PER_READ; ++i) {
      bool named = false;
      for (int k = 0; k < matches && !named; ++k) named = strcmp(match[k], wanted[i]->match) == 0;
      if (named) continue;
      if (matches) text_str(&body, ",");
      add_key(&body, wanted[i]->match);
      match[matches++] = wanted[i]->match;
    }
    text_str(&body, "]}}}");
    ok = !body.failed && store_read(j, "BatchGetItem", body.data, &answer);
    if (!ok) break;
    /* those it had no room for are asked for again; any other it did not send is gone */
    const char *unread = js_get(js_get(js_get(answer.data, "UnprocessedKeys"), MATCHES_TABLE), "Keys");
    int kept = 0;
    for (int i = 0; i < left; ++i) {
      const candidate *c = wanted[i];
      bool asked = false, waits = false;
      for (int k = 0; k < matches && !asked; ++k) asked = strcmp(match[k], c->match) == 0;
      char id[2 * ID_MAX + 2];
      for (const char *key = asked ? js_first(unread) : NULL; key && !waits; key = js_next(key))
        waits = attribute_text(key, "id", id, sizeof(id)) && strcmp(id, c->match) == 0;
      if (!asked || waits) {
        wanted[kept++] = c;
        continue;
      }
      size_t size = 0;
      uint8_t *data = NULL;
      for (const char *item = js_first(js_get(js_get(answer.data, "Responses"), MATCHES_TABLE)); item; item = js_next(item))
        if (attribute_text(item, "id", id, sizeof(id)) && strcmp(id, c->match) == 0) {
          data = ghost_in(item, c, &size);
          break;
        }
      fprintf(f, "ghost %s %s %.9g %ld\n", c->match, c->ghost, (double)c->time, (long)size);
      if (size) fwrite(data, 1, size, f);
      fputc('\n', f);
      free(data);
    }
    if (fflush(f) != 0 || ferror(f)) ok = fail(j, "The replays could not be saved.");
    idle = kept < left ? 0 : idle + 1;
    left = kept;
    if (idle > 5) ok = fail(j, "Bike Race's match server is busy.");
    if (left) pause_ms(100 << idle);
  }
  text_free(&body);
  text_free(&answer);
  free(wanted);
  fclose(f);
  return ok;
}

/* Downloads the fastest of j->run whose ghost is there, unless it is saved. */
static bool fetch_ghost(job *j) {
  text body = {0}, answer = {0};
  bool ok = false;
  atomic_store(&j->stage, STAGE_GHOST);
  for (int i = 0; i < j->run.count && !ok && !stopped(j); ++i) {
    const candidate *c = &j->run.best[i];
    size_t size = 0;
    uint8_t *packed = NULL;
    char *ghost = NULL, time_key[8];
    if (load_ghost(j->saved, c, &packed, &size)) goto unpack;
    if (!connect_store(j)) goto done;
    atomic_store(&j->stage, STAGE_GHOST);
    text_free(&body);
    /* a batch of one: the game only reads matches in batches, and the store takes no other read of them */
    const char *record = strcmp(c->ghost, RECORD_GHOST) == 0 ? strchr(c->match, '/') : NULL;
    const char *table = record ? RECORDS_TABLE : MATCHES_TABLE;
    text_str(&body, "{\"RequestItems\":{\"");
    text_str(&body, table);
    text_str(&body, "\":{\"ProjectionExpression\":\"");
    text_str(&body, c->ghost);
    text_str(&body, record ? ",#t\",\"ExpressionAttributeNames\":{\"#t\":\"time\"},\"Keys\":[" : ",");
    if (record) {
      text_str(&body, "{\"player_id\":{\"S\":\"");
      text_add(&body, c->match, (size_t)(record - c->match));
      text_str(&body, "\"},\"best_time_id\":{\"S\":\"");
      text_str(&body, record + 1);
      text_str(&body, "\"}}");
    } else {
      text_str(&body, ghost_time(c->ghost, time_key));
      text_str(&body, "\",\"Keys\":[");
      add_key(&body, c->match);
    }
    text_str(&body, "]}}}");
    const char *item = NULL;
    for (int attempt = 0; attempt < 5 && !item && !stopped(j); ++attempt) {
      if (attempt) pause_ms(200 << attempt);
      if (body.failed || !store_read(j, "BatchGetItem", body.data, &answer)) goto done;
      item = js_first(js_get(js_get(answer.data, "Responses"), table));
      if (!js_get(js_get(answer.data, "UnprocessedKeys"), table)) break;
    }
    packed = item ? ghost_in(item, c, &size) : NULL;
  unpack:
    ghost = packed ? unpack_ghost(packed, size) : NULL;
    ok = ghost && write_recording(j, c, ghost);
    free(ghost);
    free(packed);
    if (ok) snprintf(j->name, sizeof(j->name), "%s - %.3fs", c->player, (double)c->time);
  }
  if (!ok) {
    const char *why = j->run.count    ? " The run that matches has no replay."
                      : j->unfinished ? " The runs that match did not finish."
                      : j->other_bike ? " There are runs on this level with other bikes."
                                      : "";
    snprintf(j->message, sizeof(j->message), "No replay on %s with %s.%s", j->level_name, j->bike_name, why);
  }
done:
  text_free(&body);
  text_free(&answer);
  return ok;
}

static int run_order(const void *pa, const void *pb) {
  const run *a = (const run *)pa, *b = (const run *)pb;
  if (a->world != b->world) return a->world - b->world;
  if (a->level != b->level) return a->level - b->level;
  return a->bike - b->bike;
}

static bool search(job *j) {
  if (j->kind == JOB_FETCH) return fetch_ghost(j);
  if (j->kind == JOB_SAVE) return save_ghosts(j);
  if (!find_runs(j)) return false;
  if (j->kind == JOB_FIND) return fetch_ghost(j);
  if (j->run_count == 0) return fail(j, "This player has no finished runs.");
  qsort(j->runs, (size_t)j->run_count, sizeof(run), run_order);
  return true;
}

static void job_free(job *j) {
  text_free(&j->recording);
  free(j->runs);
  free(j);
}

static void job_run(job *j) {
  while (atomic_flag_test_and_set(&g_searching)) pause_ms(20);
  j->curl = curl_easy_init();
  j->ok = j->curl ? search(j) : fail(j, "Could not start the download.");
  if (j->curl) curl_easy_cleanup(j->curl);
  j->curl = NULL;
  atomic_flag_clear(&g_searching);
  /* whoever comes second frees it: the window when it still waits, else this thread */
  if (atomic_exchange(&j->state, JOB_DONE) == JOB_ABANDONED) job_free(j);
}

#ifdef _WIN32
static void __cdecl job_thread(void *arg) { job_run((job *)arg); }
#else
static void *job_thread(void *arg) {
  job_run((job *)arg);
  return NULL;
}
#endif

/* ---- the window --------------------------------------------------------------------------- */

static job *g_job;
static bool g_open_popup, g_focus_link;
static char g_link[2048];
static char g_message[320];

static void drop_job(job **slot) {
  if (*slot && atomic_exchange(&(*slot)->state, JOB_ABANDONED) == JOB_DONE) job_free(*slot);
  *slot = NULL;
}

/* Where a link's runs are saved, without the extension. */
static void saved_path(const ft_engine_api *engine, const char *link, char *out, size_t size) {
  static bool made;
  if (!made) {
    engine->resolve_cache_path("replays", out, size);
#ifdef _WIN32
    _mkdir(out);
#else
    mkdir(out, 0755);
#endif
    made = true;
  }
  sha256 s;
  uint8_t digest[32];
  sha256_start(&s);
  sha256_add(&s, link, strlen(link));
  sha256_end(&s, digest);
  char name[40] = "replays/";
  for (int i = 0; i < 12; ++i) snprintf(name + 8 + 2 * i, 3, "%02x", digest[i]);
  engine->resolve_cache_path(name, out, size);
}

/* Starts a job into *slot; `link` is the one the run came from when downloading, and `wanted` is the run to find or download. */
static void start_job(const ft_engine_api *engine, job **slot, int kind, const char *link, const br_replay_target *target, const run *wanted) {
  static bool ready;
  if (!ready) curl_global_init(CURL_GLOBAL_DEFAULT);
  ready = true;
  if (kind != JOB_SAVE) g_message[0] = 0;
  job *j = (job *)calloc(1, sizeof(*j));
  if (!j) return;
  snprintf(j->link, sizeof(j->link), "%s", link);
  j->kind = kind;
  if (kind == JOB_FETCH || kind == JOB_SAVE) saved_path(engine, link, j->saved, sizeof(j->saved));
  if (wanted) j->run = *wanted;
  if (target) {
    j->bike_code = target->bike_code;
    snprintf(j->level_name, sizeof(j->level_name), "%s", target->level_name);
    snprintf(j->bike_name, sizeof(j->bike_name), "%s", target->bike_name);
  }
  engine->resolve_cache_path("replay_device.txt", j->device_file, sizeof(j->device_file));
#ifdef _WIN32
  const bool started = _beginthread(job_thread, 0, j) != (uintptr_t)-1L;
#else
  pthread_t thread;
  const bool started = pthread_create(&thread, NULL, job_thread, j) == 0;
  if (started) pthread_detach(thread);
#endif
  if (started) *slot = j;
  else {
    job_free(j);
    snprintf(g_message, sizeof(g_message), "Could not start the search.");
  }
}

void br_replay_open(void) {
  g_open_popup = g_focus_link = true;
  g_message[0] = 0;
}

static void show_progress(job *j) {
  const int matches = atomic_load(&j->matches);
  switch (atomic_load(&j->stage)) {
  case STAGE_LINK: igText("Opening the link..."); break;
  case STAGE_CONNECT: igText("Connecting..."); break;
  case STAGE_MATCHES: igText("Searching... %d matches", matches); break;
  default: igText("Downloading the replay..."); break;
  }
}

/* --- the maps menu's search --- */

typedef struct found_run {
  run run;
  int link;   /* in g_links */
  bool known; /* the level and the bike are there to open */
  char level_name[96], bike_name[96], level_id[64];
  int64_t bike_code;
} found_run;

static job *g_list_job, *g_fetch_job, *g_save_job;
static found_run *g_found;
static int g_found_count, g_found_room;
static found_run g_clicked; /* the run being downloaded, or downloaded last */
static char g_maps_message[320];

/* Links of the search under way, looked up one after another. */
static char **g_links;
static int g_link_count, g_link_next, g_link_failed;
static bool g_keep;     /* they are a file's: what they had is saved */
static bool g_refresh;  /* look them up even when that is there */
static int g_save_next; /* the link whose ghosts are saved next */
static bool g_many; /* the runs are of several players: each with its name */

/* A replay waiting for its level to open. */
static struct {
  bool waiting;
  unsigned opens; /* levels opened before it was asked for */
  int world, level;
  int64_t bike_code;
  char name[128];
  text recording;
} g_next;

void br_replay_forget(void) {
  text_free(&g_next.recording);
  g_next.waiting = false;
}

/* The map, then the bike, then the time. */
static int found_order(const void *pa, const void *pb) {
  const found_run *a = (const found_run *)pa, *b = (const found_run *)pb;
  const int order = run_order(&a->run, &b->run);
  if (order) return order;
  return (a->run.best[0].time > b->run.best[0].time) - (a->run.best[0].time < b->run.best[0].time);
}

static bool same_ride(const run *a, const run *b) {
  return a->world == b->world && a->level == b->level && a->bike == b->bike && strcmp(a->best[0].match, b->best[0].match) == 0 &&
         strcmp(a->best[0].ghost, b->best[0].ghost) == 0;
}

/* Adds a player's runs to the list. */
static void list_found(const run *runs, int count, int link, br_replay_describe describe) {
  const int before = g_found_count;
  if (before + count > g_found_room) {
    const int room = 2 * (before + count);
    found_run *grown = (found_run *)realloc(g_found, (size_t)room * sizeof(*g_found));
    if (!grown) return;
    g_found = grown;
    g_found_room = room;
  }
  for (int i = 0; i < count; ++i) {
    bool there = false; /* two links of one player */
    for (int k = 0; k < before && !there; ++k) there = same_ride(&g_found[k].run, &runs[i]);
    if (there) continue;
    found_run *f = &g_found[g_found_count++];
    memset(f, 0, sizeof(*f));
    f->run = runs[i];
    f->link = link;
    br_replay_target t = {.world = f->run.world, .level = f->run.level, .bike = f->run.bike};
    f->known = describe(&t, f->level_id, sizeof(f->level_id));
    f->bike_code = t.bike_code;
    snprintf(f->level_name, sizeof(f->level_name), "%s", t.level_name);
    snprintf(f->bike_name, sizeof(f->bike_name), "%s", t.bike_name);
  }
  qsort(g_found, (size_t)g_found_count, sizeof(*g_found), found_order);
}

/* Lists what a link had the last time; false when nothing is saved. */
static bool list_saved(const ft_engine_api *engine, int link, br_replay_describe describe) {
  char path[1024];
  int count;
  saved_path(engine, g_links[link], path, sizeof(path));
  run *runs = load_runs(path, &count);
  if (!runs) return false;
  list_found(runs, count, link, describe);
  free(runs);
  return true;
}

/* Saves the ghosts of the links looked up, one link after another, while nothing else is downloading. */
static void save_step(const ft_engine_api *engine) {
  if (g_save_job && atomic_load(&g_save_job->state) == JOB_DONE) {
    if (!g_save_job->ok) g_save_next = g_link_count; /* (the rest the next time the file is opened) */
    drop_job(&g_save_job);
  }
  if (!g_keep || g_save_job || g_list_job || g_fetch_job || g_link_next < g_link_count || g_save_next >= g_link_count) return;
  start_job(engine, &g_save_job, JOB_SAVE, g_links[g_save_next++], NULL, NULL);
}

/* Something the user waits for goes first; the link is gone on with afterwards. */
static void save_pause(void) {
  if (g_save_job) --g_save_next;
  drop_job(&g_save_job);
}

/* --- link files --- */

/* Text files of links opened before: their names and links, kept in one file in the cache folder. */
typedef struct link_file {
  char name[128];
  char **links;
  int count;
} link_file;

static link_file g_files[MAX_LINK_FILES];
static int g_file_count;
static int g_file_run = -1; /* a file to search, picked outside the window (the file dialog's answer) */
static bool g_file_refresh;

static void links_free(char ***links, int *count) {
  for (int i = 0; i < *count; ++i) free((*links)[i]);
  free(*links);
  *links = NULL;
  *count = 0;
}

static void links_add(char ***links, int *count, const char *link, size_t n) {
  if (n == 0 || n >= sizeof(g_link) || *count >= MAX_LINKS) return;
  for (int i = 0; i < *count; ++i)
    if (strlen((*links)[i]) == n && memcmp((*links)[i], link, n) == 0) return;
  char **grown = (char **)realloc(*links, (size_t)(*count + 1) * sizeof(char *));
  if (!grown) return;
  *links = grown;
  char *copy = (char *)malloc(n + 1);
  if (!copy) return;
  memcpy(copy, link, n);
  copy[n] = 0;
  grown[(*count)++] = copy;
}

static bool starts_with(const char *s, const char *lower) {
  for (; *lower; ++s, ++lower)
    if (tolower((unsigned char)*s) != *lower) return false;
  return true;
}

/* Where the next address in s starts, or its end. */
static const char *address_start(const char *s) {
  static const char *const kStarts[] = {"http://", "https://", "http%3a", "https%3a", "bikerace://", "www.bikerace.me/", "bikerace.me/", "me.breaddevv.com/"};
  for (; *s; ++s)
    for (size_t i = 0; i < sizeof(kStarts) / sizeof(kStarts[0]); ++i)
      if (starts_with(s, kStarts[i])) return s;
  return s;
}

/* Every multiplayer link in a text, whatever is around and between them. */
static void links_in_text(const char *text, char ***links, int *count) {
  static const char *const kBreaks = " \t\r\n\"'<>(){}[]|,;`";
  for (const char *p = text; *(p += strspn(p, kBreaks));) {
    const size_t n = strcspn(p, kBreaks);
    char word[sizeof(g_link)];
    if (n < sizeof(word)) {
      memcpy(word, p, n);
      word[n] = 0;
      const char *at = address_start(word);
      while (*at) {
        const char *colon = at + strcspn(at, ":/?"), *host = strncmp(colon, "://", 3) == 0 ? colon + 3 : at;
        const char *next = address_start(host + strcspn(host, "/?"));
        /* (one address inside another's query is part of it) */
        const char *query = strchr(at, '?');
        if (query && query < next) next = word + n;
        char link[sizeof(g_link)], id[ID_MAX + 1], name[64];
        snprintf(link, sizeof(link), "%.*s", (int)(next - at), at);
        const char *path = NULL;
        bool ok = link_site(link, &path) && id_char(path[0]);
        if (!ok) {
          ok = link_player(link, id, name, sizeof(name));
          char decoded[sizeof(g_link)];
          snprintf(decoded, sizeof(decoded), "%s", link);
          percent_decode(decoded);
          if (!ok) ok = link_player(decoded, id, name, sizeof(name));
          /* any site's address may have an id: only the game's invites have this */
          ok = ok && strstr(decoded, "newgame") != NULL;
        }
        if (ok) links_add(links, count, link, strlen(link));
        at = next;
      }
    }
    p += n;
  }
}

static void files_save(const ft_engine_api *engine) {
  char path[1024];
  engine->resolve_cache_path("replay_files.txt", path, sizeof(path));
  FILE *f = fopen(path, "wb");
  if (!f) return;
  for (int i = 0; i < g_file_count; ++i) {
    fprintf(f, "file %s\n", g_files[i].name);
    for (int k = 0; k < g_files[i].count; ++k) fprintf(f, "%s\n", g_files[i].links[k]);
  }
  fclose(f);
}

static void files_load(const ft_engine_api *engine) {
  static bool loaded;
  if (loaded) return;
  loaded = true;
  char path[1024], line[sizeof(g_link) + 8];
  engine->resolve_cache_path("replay_files.txt", path, sizeof(path));
  FILE *f = fopen(path, "rb");
  if (!f) return;
  link_file *file = NULL;
  while (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (strncmp(line, "file ", 5) == 0) {
      if (g_file_count == MAX_LINK_FILES) break;
      file = &g_files[g_file_count++];
      snprintf(file->name, sizeof(file->name), "%s", line + 5);
    } else if (file) links_add(&file->links, &file->count, line, strlen(line));
  }
  fclose(f);
}

static void file_remove(const ft_engine_api *engine, int at) {
  links_free(&g_files[at].links, &g_files[at].count);
  memmove(&g_files[at], &g_files[at + 1], (size_t)(g_file_count - at - 1) * sizeof(g_files[0]));
  memset(&g_files[--g_file_count], 0, sizeof(g_files[0]));
  files_save(engine);
}

/* Reads a text file's links and puts it first in the list (in place of one of the same name). */
static void file_opened(void *user, const char *path) {
  const ft_engine_api *engine = (const ft_engine_api *)user;
  if (!path || !path[0]) return;
  void *data = NULL;
  size_t size = 0;
  if (!engine->read_file(path, &data, &size) || !data) {
    snprintf(g_maps_message, sizeof(g_maps_message), "The file could not be read.");
    return;
  }
  char *copy = (char *)malloc(size + 1);
  size_t n = 0;
  for (size_t i = 0; copy && i < size; ++i) /* (UTF-16 becomes plain text without its zeros) */
    if (((const char *)data)[i]) copy[n++] = ((const char *)data)[i];
  engine->free_file_data(data);
  if (!copy) return;
  copy[n] = 0;
  link_file file = {0};
  links_in_text(copy, &file.links, &file.count);
  free(copy);
  if (file.count == 0) {
    snprintf(g_maps_message, sizeof(g_maps_message), "There are no multiplayer links in this file.");
    return;
  }
  const char *slash = strrchr(path, '/'), *back = strrchr(path, '\\');
  const char *name = back && (!slash || back > slash) ? back + 1 : slash ? slash + 1 : path;
  snprintf(file.name, sizeof(file.name), "%s", name);
  char *dot = strrchr(file.name, '.');
  if (dot && dot != file.name) *dot = 0;
  for (int i = 0; i < g_file_count; ++i)
    if (strcmp(g_files[i].name, file.name) == 0) {
      file_remove(engine, i);
      break;
    }
  if (g_file_count == MAX_LINK_FILES) file_remove(engine, g_file_count - 1);
  memmove(&g_files[1], &g_files[0], (size_t)g_file_count * sizeof(g_files[0]));
  g_files[0] = file;
  ++g_file_count;
  files_save(engine);
  g_file_run = 0;
}

/* Starts looking up links; what was listed before goes. */
static void search_links(char *const *links, int count, bool keep, bool refresh) {
  drop_job(&g_list_job);
  drop_job(&g_save_job);
  links_free(&g_links, &g_link_count);
  for (int i = 0; i < count; ++i) links_add(&g_links, &g_link_count, links[i], strlen(links[i]));
  g_link_next = g_link_failed = g_found_count = g_save_next = 0;
  g_keep = keep;
  g_refresh = refresh;
  g_many = count > 1;
  g_maps_message[0] = 0;
  memset(&g_clicked, 0, sizeof(g_clicked));
}

/* The files opened before, a button each. */
static void files_row(const ft_engine_api *engine) {
  int removed = -1;
  for (int i = 0; i < g_file_count; ++i) {
    igPushID_Int(i);
    if (i) igSameLine(0.f, 6.f);
    if (i && igGetContentRegionAvail().x < igCalcTextSize(g_files[i].name, NULL, false, -1.f).x + 16.f) igNewLine();
    if (igSmallButton(g_files[i].name)) g_file_run = i;
    if (igIsItemHovered(0)) igSetTooltip("%d link%s. Right-click to update or remove.", g_files[i].count, g_files[i].count == 1 ? "" : "s");
    if (igBeginPopupContextItem("file", ImGuiPopupFlags_MouseButtonRight)) {
      if (igMenuItem_Bool("Update", NULL, false, true)) g_file_run = i, g_file_refresh = true;
      if (igIsItemHovered(0)) igSetTooltip("Looks for new runs.");
      if (igMenuItem_Bool("Remove", NULL, false, true)) removed = i;
      igEndPopup();
    }
    igPopID();
  }
  if (removed >= 0) file_remove(engine, removed);
}

/* The highlight of a row in a table is the row only when the item spacing is its cell padding (see
 * bike_picker_row in bikerace_game.c, whose list this one looks like). */
static bool found_row(const found_run *f, bool selected) {
  const ImGuiStyle *style = igGetStyle();
  igTableNextRow(0, 0.f);
  igTableNextColumn();
  if (!f->known) igBeginDisabled(true);
  igPushStyleVar_Vec2(ImGuiStyleVar_ItemSpacing, (ImVec2){style->ItemSpacing.x, style->CellPadding.y * 2.f});
  const bool clicked = igSelectable_Bool(f->level_name, selected, ImGuiSelectableFlags_SpanAllColumns, (ImVec2){0.f, 0.f});
  igPopStyleVar(1);
  if (!f->known && igIsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) igSetTooltip("Your imported APKs do not have this map or bike.");
  igTableNextColumn();
  igTextUnformatted(f->bike_name, NULL);
  if (g_many) {
    igTableNextColumn();
    igTextUnformatted(f->run.best[0].player, NULL);
  }
  igTableNextColumn();
  igText("%.3f", (double)f->run.best[0].time);
  if (!f->known) igEndDisabled();
  return clicked;
}

/* Text anywhere in the map, bike or player's name, in any case. */
static bool found_matches(const found_run *f, const char *filter) {
  char all[320];
  snprintf(all, sizeof(all), "%s %s %s", f->level_name, f->bike_name, f->run.best[0].player);
  for (const char *p = all; *p; ++p) {
    size_t k = 0;
    while (filter[k] && tolower((unsigned char)p[k]) == tolower((unsigned char)filter[k])) ++k;
    if (!filter[k]) return true;
  }
  return !filter[0];
}

bool br_replay_maps(const ft_engine_api *engine, br_replay_describe describe, unsigned opens) {
  files_load(engine);
  if (g_list_job && atomic_load(&g_list_job->state) == JOB_DONE) {
    job *j = g_list_job;
    const int link = g_link_next - 1;
    if (j->ok) {
      if (g_keep) {
        char path[1024];
        saved_path(engine, g_links[link], path, sizeof(path));
        save_runs(path, j->runs, j->run_count);
      }
      list_found(j->runs, j->run_count, link, describe);
    } else if (!g_keep || !list_saved(engine, link, describe)) {
      ++g_link_failed;
      snprintf(g_maps_message, sizeof(g_maps_message), "%s", j->message[0] ? j->message : "The search failed.");
    }
    drop_job(&g_list_job);
  }
  if (g_fetch_job && atomic_load(&g_fetch_job->state) == JOB_DONE) {
    job *j = g_fetch_job;
    if (!j->ok) snprintf(g_maps_message, sizeof(g_maps_message), "%s", j->message[0] ? j->message : "The search failed.");
    else {
      /* the replay is here: open its level, and add it once that is there */
      const found_run *f = &g_clicked;
      br_replay_forget();
      g_next.waiting = true;
      g_next.opens = opens;
      g_next.world = f->run.world;
      g_next.level = f->run.level;
      g_next.bike_code = f->bike_code;
      snprintf(g_next.name, sizeof(g_next.name), "%s", j->name);
      g_next.recording = j->recording;
      memset(&j->recording, 0, sizeof(j->recording));
      if (!engine->request_level(f->level_id)) {
        br_replay_forget();
        snprintf(g_maps_message, sizeof(g_maps_message), "The map could not be opened.");
      }
    }
    drop_job(&g_fetch_job);
  }

  const bool back = igButton("< Maps", (ImVec2){0, 0});
  igSameLine(0.f, 8.f);
  igSetNextItemWidth(260.f);
  bool go = igInputTextWithHint("##link", "Multiplayer link", g_link, sizeof(g_link), ImGuiInputTextFlags_EnterReturnsTrue, NULL, NULL);
  igSameLine(0.f, 8.f);
  go |= igButton("Search", (ImVec2){0, 0});
  igSameLine(0.f, 8.f);
  if (igButton("Open link file...", (ImVec2){0, 0}) && engine->open_file_dialog)
    engine->open_file_dialog("Text file with multiplayer links", "txt", file_opened, (void *)engine);
  if (igIsItemHovered(0)) igSetTooltip("A text file with any number of links: the runs of all their players in one list.");
  files_row(engine);
  if (go && g_link[0] && !g_fetch_job) {
    char *const one = g_link;
    search_links(&one, 1, false, false);
  }
  if (g_file_run >= 0 && g_file_run < g_file_count && !g_fetch_job)
    search_links(g_files[g_file_run].links, g_files[g_file_run].count, true, g_file_refresh);
  if (!g_fetch_job) g_file_run = -1, g_file_refresh = false;
  for (int read = 0; read < 10 && !g_list_job && !g_fetch_job && g_link_next < g_link_count; ++read) { /* (a few a frame) */
    const int link = g_link_next++;
    if (g_keep && !g_refresh && list_saved(engine, link, describe)) continue;
    start_job(engine, &g_list_job, JOB_LIST, g_links[link], NULL, NULL);
    break;
  }
  save_step(engine);

  const bool searching = g_list_job || g_link_next < g_link_count;
  if (g_fetch_job) show_progress(g_fetch_job);
  else if (searching && g_many) igText("Link %d of %d...", g_link_next, g_link_count);
  else if (g_list_job) show_progress(g_list_job);
  else if (g_many && g_link_failed) {
    igText("%d runs. %d of %d links did not work.", g_found_count, g_link_failed, g_link_count);
    if (igIsItemHovered(0)) igSetTooltip("%s", g_maps_message);
  } else if (g_maps_message[0]) igTextWrapped("%s", g_maps_message);
  else if (g_found_count > 0) igText("%d runs. Click one to open it.", g_found_count);

  if (g_save_job && !g_fetch_job && g_found_count > 0 && atomic_load(&g_save_job->stage) == STAGE_GHOST) {
    igSameLine(0.f, 8.f);
    igText("Saving replays, link %d of %d...", g_save_next, g_link_count);
  }

  static char filter[64];
  if (g_found_count > 0) {
    igSetNextItemWidth(260.f);
    igInputTextWithHint("##filter", g_many ? "Map, bike or player" : "Map or bike", filter, sizeof(filter), 0, NULL, NULL);
  }
  const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY;
  if (g_found_count > 0 && igBeginTable(g_many ? "players' runs" : "runs", g_many ? 4 : 3, flags, (ImVec2){0, 0}, 0)) {
    igTableSetupScrollFreeze(0, 1);
    igTableSetupColumn("Map", ImGuiTableColumnFlags_WidthStretch, 0, 0);
    igTableSetupColumn("Bike", ImGuiTableColumnFlags_WidthStretch, 0, 0);
    if (g_many) igTableSetupColumn("Player", ImGuiTableColumnFlags_WidthStretch, 0, 0);
    igTableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 0, 0);
    igTableHeadersRow();
    const found_run *clicked = NULL;
    static int *shown, room; /* (kept from frame to frame) */
    int count = 0;
    if (room < g_found_count) {
      int *grown = (int *)realloc(shown, (size_t)g_found_count * sizeof(int));
      if (grown) shown = grown, room = g_found_count;
    }
    for (int i = 0; i < g_found_count && i < room; ++i)
      if (found_matches(&g_found[i], filter)) shown[count++] = i;
    ImGuiListClipper *clipper = ImGuiListClipper_ImGuiListClipper(); /* a file's links can have thousands of runs */
    ImGuiListClipper_Begin(clipper, count, -1.f);
    while (ImGuiListClipper_Step(clipper))
      for (int row = clipper->DisplayStart; row < clipper->DisplayEnd; ++row) {
        const found_run *f = &g_found[shown[row]];
        igPushID_Int(shown[row]);
        if (found_row(f, g_clicked.run.count && same_ride(&f->run, &g_clicked.run)) && !g_fetch_job) clicked = f;
        igPopID();
      }
    ImGuiListClipper_destroy(clipper);
    igEndTable();
    if (clicked) {
      g_clicked = *clicked;
      const br_replay_target t = {.bike_code = g_clicked.bike_code, .level_name = g_clicked.level_name, .bike_name = g_clicked.bike_name};
      g_maps_message[0] = 0;
      save_pause();
      start_job(engine, &g_fetch_job, JOB_FETCH, g_links[g_clicked.link], &t, &g_clicked.run);
    }
  }
  if (back) {
    drop_job(&g_list_job);
    drop_job(&g_fetch_job);
    g_link_next = g_link_count;
  }
  return !back;
}

/* Adds the replay a map was opened for, once that map is the open level. */
static void add_waiting(const ft_engine_api *engine, const br_replay_target *target, unsigned opens) {
  if (!g_next.waiting || opens == g_next.opens) return;
  if (target->world == g_next.world && target->level == g_next.level) {
    if (!engine->timeline_world_count || engine->timeline_world_count() == 0) return;
    engine->set_starting_int(0, "bike", g_next.bike_code);
    if (!engine->import_recording(g_next.name, g_next.recording.data, g_next.recording.size, "bike", g_next.bike_code)) {
      br_replay_open();
      snprintf(g_message, sizeof(g_message), "The replay could not be added.");
    }
  }
  br_replay_forget();
}

void br_replay_ui(const ft_engine_api *engine, const br_replay_target *target, unsigned opens) {
  add_waiting(engine, target, opens);
  save_step(engine);
  if (g_open_popup) igOpenPopup_Str("Replay", 0);
  g_open_popup = false;
  bool open = true;
  const float em = igGetFontSize();
  ImGuiViewport *view = igGetMainViewport();
  igSetNextWindowPos((ImVec2){view->WorkPos.x + view->WorkSize.x * .5f, view->WorkPos.y + view->WorkSize.y * .5f}, ImGuiCond_Appearing,
                     (ImVec2){.5f, .5f});
  if (!igBeginPopupModal("Replay", &open, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
    if (g_job) drop_job(&g_job); /* closed while searching */
    return;
  }
  bool imported = false;
  if (g_job && atomic_load(&g_job->state) == JOB_DONE) {
    job *j = g_job;
    if (!j->ok) snprintf(g_message, sizeof(g_message), "%s", j->message[0] ? j->message : "The search failed.");
    else if (j->run.world != target->world || j->run.level != target->level) snprintf(g_message, sizeof(g_message), "The level changed during the search.");
    else {
      imported = engine->import_recording(j->name, j->recording.data, j->recording.size, "bike", j->bike_code);
      if (!imported) snprintf(g_message, sizeof(g_message), "The replay could not be added.");
    }
    drop_job(&g_job);
  }
  const bool searching = g_job != NULL;
  const char *problem = target->world < 1   ? "Replays are only on the game's own levels."
                        : target->bike < 0 ? "Multiplayer does not have the selected bike."
                                           : NULL;
  igBeginDisabled(searching);
  if (g_focus_link) igSetKeyboardFocusHere(0);
  g_focus_link = false;
  igSetNextItemWidth(em * 26.f);
  bool go = igInputTextWithHint("##link", "Multiplayer link", g_link, sizeof(g_link), ImGuiInputTextFlags_EnterReturnsTrue, NULL, NULL);
  igSameLine(0.f, -1.f);
  igBeginDisabled(problem != NULL || !g_link[0]);
  go |= igButton(ICON_FA_FILE_IMPORT " Import", (ImVec2){0, 0});
  if (igIsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) igSetTooltip("%s, %s", target->level_name, target->bike_name);
  igEndDisabled();
  igEndDisabled();
  if (go && !searching && !problem && g_link[0]) {
    const run wanted = {.world = target->world, .level = target->level, .bike = target->bike};
    start_job(engine, &g_job, JOB_FIND, g_link, target, &wanted);
  }

  igPushTextWrapPos(em * 32.f);
  if (g_job) {
    show_progress(g_job);
  } else if (problem || g_message[0]) {
    igTextColored((ImVec4){1.f, .45f, .4f, 1.f}, "%s", problem ? problem : g_message);
  }
  igPopTextWrapPos();
  if (imported || !open) igCloseCurrentPopup();
  igEndPopup();
}
