/* UCL browser: user created levels from a level server laid out like the game's (see br_ucl.h).
 *
 * Network work runs on background threads (libcurl): the featured lists, the thumbnails and the
 * level files. Textures are made on the UI thread, which is the only one allowed to. Downloads go
 * into the module's cache directory as flat files:
 *   ucl_server.txt     the server address in use
 *   ucl_<id>.brtrack   a level
 *   ucl_<id>.jpg       its thumbnail
 *   ucl_<id>.title     its title, so a level opened later (or from a project) keeps its name
 *   ucl_<id>.code      its share code, when it was opened by code */
#include "br_ucl.h"

#include <cimgui.h>
#include <curl/curl.h>

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "stb_image.h"

#ifdef _WIN32
#include <process.h>
#include <windows.h>
static CRITICAL_SECTION g_lock;
static void lock_init(void) { InitializeCriticalSection(&g_lock); }
static void lock(void) { EnterCriticalSection(&g_lock); }
static void unlock(void) { LeaveCriticalSection(&g_lock); }
typedef void thread_fn(void *);
static bool spawn(thread_fn *fn, void *arg) { return _beginthread(fn, 0, arg) != (uintptr_t)-1L; }
#define THREAD_FN(name) static void __cdecl name(void *arg)
#define THREAD_RETURN return
#else
#include <pthread.h>
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock_init(void) {}
static void lock(void) { pthread_mutex_lock(&g_lock); }
static void unlock(void) { pthread_mutex_unlock(&g_lock); }
typedef void *thread_fn(void *);
static bool spawn(thread_fn *fn, void *arg) {
  pthread_t t;
  if (pthread_create(&t, NULL, fn, arg) != 0) return false;
  pthread_detach(t);
  return true;
}
#define THREAD_FN(name) static void *name(void *arg)
#define THREAD_RETURN return NULL
#endif

#define UCL_MAX 512
#define UCL_ID_MAX 64
#define UCL_MAX_DOWNLOAD (16u << 20)

enum { LIST_TODAY, LIST_EVENT, LIST_COUNT };
static const char *const kListPath[LIST_COUNT] = {"featured/today", "featured/event"};
static const char *const kListName[LIST_COUNT] = {"Featured today", "Event"};

typedef struct ucl_entry {
  char id[UCL_ID_MAX + 1];
  char title[128];
  char thumb_url[512];
  int list;
  int thumb_state; /* 0 not started, 1 downloading, 2 pixels ready, 3 texture made, -1 none */
  uint8_t *pixels;
  int w, h;
  ft_texture *texture;
  uint64_t texture_id;
} ucl_entry;

/* Shared with the threads, under g_lock. */
static ucl_entry g_entries[UCL_MAX];
static int g_count;
static int g_list_state; /* 0 not fetched, 1 fetching, 2 done, -1 failed */
static char g_list_message[256];
static int g_generation; /* a refresh makes older threads' results stale */
static char g_open_id[UCL_ID_MAX + 1];
static char g_open_title[128];
static int g_open_state; /* 0 idle, 1 downloading, 2 ready to open, -1 failed */
static char g_open_message[256];

/* UI thread only (the threads get copies). */
static bool g_ready;
static char g_server[512];
static char g_server_edit[512];
static bool g_server_typed; /* "Custom" is picked: the address is typed in */
static char g_id_edit[96];
static char g_cache_dir[1024];

/* ---- downloads ------------------------------------------------------------------ */

typedef struct buffer {
  uint8_t *data;
  size_t size;
} buffer;

static size_t write_cb(void *ptr, size_t size, size_t n, void *user) {
  buffer *b = (buffer *)user;
  const size_t add = size * n;
  if (b->size + add > UCL_MAX_DOWNLOAD) return 0;
  uint8_t *grown = (uint8_t *)realloc(b->data, b->size + add + 1);
  if (!grown) return 0;
  memcpy(grown + b->size, ptr, add);
  b->data = grown;
  b->size += add;
  b->data[b->size] = 0;
  return add;
}

/* GET url into out; false (with the reason) unless HTTP 200. */
static bool http_get(const char *url, buffer *out, char *error, size_t error_size) {
  memset(out, 0, sizeof(*out));
  CURL *curl = curl_easy_init();
  if (!curl) {
    snprintf(error, error_size, "could not start libcurl");
    return false;
  }
  char curl_error[CURL_ERROR_SIZE] = {0};
  curl_easy_setopt(curl, CURLOPT_URL, url);
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  /* addresses come from the server (thumb_url) and redirects: only the web, never file:// or others */
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
  /* the game's own bucket stores its featured lists gzip-compressed: let curl decompress */
  curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
  curl_easy_setopt(curl, CURLOPT_USERAGENT, "frametee-bikerace/1.0");
  const CURLcode res = curl_easy_perform(curl);
  long code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
  curl_easy_cleanup(curl);
  if (res != CURLE_OK || code != 200) {
    if (res != CURLE_OK)
      snprintf(error, error_size, "%s", curl_error[0] ? curl_error : curl_easy_strerror(res));
    else
      snprintf(error, error_size, "HTTP %ld", code);
    free(out->data);
    memset(out, 0, sizeof(*out));
    return false;
  }
  return true;
}

static bool write_whole(const char *path, const void *data, size_t size) {
  char tmp[1300];
  snprintf(tmp, sizeof(tmp), "%s.tmp", path);
  FILE *f = fopen(tmp, "wb");
  if (!f) return false;
  const bool ok = fwrite(data, 1, size, f) == size;
  if (fclose(f) != 0 || !ok) {
    remove(tmp);
    return false;
  }
  remove(path);
  return rename(tmp, path) == 0;
}

static bool read_whole(const char *path, buffer *out) {
  memset(out, 0, sizeof(*out));
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || (unsigned long)n > UCL_MAX_DOWNLOAD) {
    fclose(f);
    return false;
  }
  out->data = (uint8_t *)malloc((size_t)n + 1);
  if (!out->data || fread(out->data, 1, (size_t)n, f) != (size_t)n) {
    fclose(f);
    free(out->data);
    memset(out, 0, sizeof(*out));
    return false;
  }
  fclose(f);
  out->size = (size_t)n;
  out->data[n] = 0;
  return true;
}

static void cache_file(const char *cache_dir, const char *id, const char *ext, char *out, size_t size) {
  snprintf(out, size, "%s/ucl_%s%s", cache_dir, id, ext);
}

/* ---- the featured lists ------------------------------------------------------------ */

/* The four hex digits of a JSON "u" escape at *p, moving past them; -1 (and *p left) if they are
 * not there. */
static long json_hex4(const char **p) {
  unsigned v = 0;
  for (int i = 0; i < 4; ++i) {
    const char c = (*p)[i];
    if (!isxdigit((unsigned char)c)) return -1;
    v = v * 16u + (unsigned)(isdigit((unsigned char)c) ? c - '0' : (tolower((unsigned char)c) - 'a' + 10));
  }
  *p += 4;
  return (long)v;
}

/* Reads a JSON string at *p (just after its opening quote) into out as UTF-8, minding escapes
 * ("u" escapes too, surrogate pairs included). A character that does not fit whole is left out. */
static const char *json_string(const char *p, char *out, size_t size) {
  size_t n = 0;
  while (*p && *p != '"') {
    char bytes[4];
    size_t len = 1;
    bytes[0] = *p++;
    if (bytes[0] == '\\' && *p) {
      const char e = *p++;
      if (e == 'n') bytes[0] = '\n';
      else if (e == 't') bytes[0] = '\t';
      else if (e == 'r') bytes[0] = '\r';
      else if (e == 'b') bytes[0] = '\b';
      else if (e == 'f') bytes[0] = '\f';
      else if (e == 'u') {
        long cp = json_hex4(&p);
        if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
          const char *q = p + 2;
          const long low = json_hex4(&q);
          if (low >= 0xDC00 && low <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
            p = q;
          }
        }
        if (cp < 0 || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD; /* a broken escape: the replacement character */
        if (cp < 0x80) {
          bytes[0] = (char)cp;
        } else if (cp < 0x800) {
          bytes[0] = (char)(0xC0 | (cp >> 6));
          bytes[1] = (char)(0x80 | (cp & 0x3F));
          len = 2;
        } else if (cp < 0x10000) {
          bytes[0] = (char)(0xE0 | (cp >> 12));
          bytes[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
          bytes[2] = (char)(0x80 | (cp & 0x3F));
          len = 3;
        } else {
          bytes[0] = (char)(0xF0 | (cp >> 18));
          bytes[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
          bytes[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
          bytes[3] = (char)(0x80 | (cp & 0x3F));
          len = 4;
        }
      } else {
        bytes[0] = e;
      }
    } else if ((unsigned char)bytes[0] >= 0xC0) {
      /* raw UTF-8 in the JSON: keep the whole character together */
      while (len < 4 && ((unsigned char)*p & 0xC0) == 0x80) bytes[len++] = *p++;
    }
    if (bytes[0] == 0) continue; /* an escaped NUL would end the text early */
    if (n + len < size) {
      memcpy(out + n, bytes, len);
      n += len;
    }
  }
  if (size) out[n] = 0;
  return *p == '"' ? p + 1 : p;
}

static bool valid_id(const char *id) {
  if (!id[0] || strlen(id) > UCL_ID_MAX) return false;
  for (const char *c = id; *c; ++c)
    if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-') return false;
  return true;
}

/* {"levels":[{"id":..,"title":..,"thumb_url":..}, ...]}: appends each level object's fields. */
static int parse_list(const char *json, int list, ucl_entry *out, int room) {
  const char *p = strstr(json, "\"levels\"");
  if (!p) return 0;
  p = strchr(p, '[');
  if (!p) return 0;
  int count = 0;
  int depth = 0;
  ucl_entry cur;
  memset(&cur, 0, sizeof(cur));
  for (++p; *p && count < room; ++p) {
    if (*p == '{') {
      if (depth++ == 0) memset(&cur, 0, sizeof(cur));
    } else if (*p == '}') {
      if (--depth == 0 && valid_id(cur.id)) {
        cur.list = list;
        out[count++] = cur;
      }
    } else if (*p == ']' && depth == 0) {
      break;
    } else if (*p == '"' && depth == 1) {
      char key[32];
      p = json_string(p + 1, key, sizeof(key));
      while (*p == ' ' || *p == ':') ++p;
      if (*p != '"') {
        --p;
        continue;
      }
      char value[512];
      p = json_string(p + 1, value, sizeof(value));
      if (strcmp(key, "id") == 0) snprintf(cur.id, sizeof(cur.id), "%s", strlen(value) <= UCL_ID_MAX ? value : ""); /* too long: dropped, not cut */
      else if (strcmp(key, "title") == 0) snprintf(cur.title, sizeof(cur.title), "%s", value);
      else if (strcmp(key, "thumb_url") == 0) snprintf(cur.thumb_url, sizeof(cur.thumb_url), "%s", value);
      --p;
    }
  }
  return count;
}

typedef struct list_job {
  int generation;
  char server[512];
  char cache_dir[1024];
} list_job;

THREAD_FN(thumb_thread);

THREAD_FN(list_thread) {
  list_job *job = (list_job *)arg;
  /* its own list: switching servers can start the next download before this one ends */
  ucl_entry *found = (ucl_entry *)calloc(UCL_MAX, sizeof(*found));
  int total = 0, lists_ok = 0;
  char error[256] = "";
  if (!found) snprintf(error, sizeof(error), "out of memory");
  for (int l = 0; found && l < LIST_COUNT; ++l) {
    char url[700];
    snprintf(url, sizeof(url), "%s/%s", job->server, kListPath[l]);
    buffer b;
    char why[200];
    if (!http_get(url, &b, why, sizeof(why))) {
      /* the event list is optional: a server without one answers 404 */
      if (l == LIST_TODAY) snprintf(error, sizeof(error), "%s: %s", kListPath[l], why);
      continue;
    }
    ++lists_ok;
    total += parse_list((const char *)b.data, l, found + total, UCL_MAX - total);
    free(b.data);
  }
  lock();
  if (job->generation == g_generation) {
    if (found) memcpy(g_entries, found, sizeof(found[0]) * (size_t)total);
    g_count = total;
    g_list_state = lists_ok > 0 ? 2 : -1;
    if (lists_ok > 0)
      snprintf(g_list_message, sizeof(g_list_message), "%d level%s.", total, total == 1 ? "" : "s");
    else
      snprintf(g_list_message, sizeof(g_list_message), "Could not load the featured levels (%s).", error);
  }
  unlock();
  free(found);
  if (lists_ok > 0 && !spawn(thumb_thread, job)) free(job);
  else if (lists_ok == 0) free(job);
  THREAD_RETURN;
}

/* Thumbnails one after another (cached ones straight from the disk), decoded to RGBA here; the UI
 * thread turns them into textures. Ends when the list is replaced. */
THREAD_FN(thumb_thread) {
  list_job *job = (list_job *)arg;
  for (;;) {
    int index = -1;
    char id[UCL_ID_MAX + 1] = "", url[512] = "";
    lock();
    if (job->generation == g_generation) {
      for (int i = 0; i < g_count; ++i)
        if (g_entries[i].thumb_state == 0) {
          index = i;
          g_entries[i].thumb_state = 1;
          snprintf(id, sizeof(id), "%s", g_entries[i].id);
          snprintf(url, sizeof(url), "%s", g_entries[i].thumb_url);
          break;
        }
    }
    unlock();
    if (index < 0) break;

    char path[1200];
    cache_file(job->cache_dir, id, ".jpg", path, sizeof(path));
    buffer b;
    if (!read_whole(path, &b)) {
      char fallback[700], why[200];
      if (!url[0]) snprintf(fallback, sizeof(fallback), "%s/thumbs/%s.jpg", job->server, id);
      if (http_get(url[0] ? url : fallback, &b, why, sizeof(why))) write_whole(path, b.data, b.size);
    }
    int w = 0, h = 0, channels = 0;
    uint8_t *rgba = b.data && b.size <= INT32_MAX ? stbi_load_from_memory(b.data, (int)b.size, &w, &h, &channels, 4) : NULL;
    free(b.data);
    uint8_t *copy = NULL;
    if (rgba && w > 0 && h > 0) {
      copy = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
      if (copy) memcpy(copy, rgba, (size_t)w * (size_t)h * 4u);
    }
    if (rgba) stbi_image_free(rgba);
    lock();
    if (job->generation == g_generation && index < g_count && strcmp(g_entries[index].id, id) == 0) {
      ucl_entry *e = &g_entries[index];
      e->pixels = copy;
      e->w = w;
      e->h = h;
      e->thumb_state = copy ? 2 : -1;
      copy = NULL;
    }
    unlock();
    free(copy);
  }
  free(job);
  THREAD_RETURN;
}

/* ---- opening a level --------------------------------------------------------------- */

typedef struct open_job {
  char id[UCL_ID_MAX + 1];
  char title[128];
  char code[8]; /* the share code it was opened by, or "" */
  char server[512];
  char cache_dir[1024];
} open_job;

/* The level layout FrameTee reads (.brtrack): a big-endian float header size of 36 first. */
static bool looks_like_track(const buffer *b) {
  return b->size >= 40 && b->data[0] == 0x42 && b->data[1] == 0x10 && b->data[2] == 0 && b->data[3] == 0;
}

THREAD_FN(open_thread) {
  open_job *job = (open_job *)arg;
  char path[1200], url[700], why[200] = "";
  cache_file(job->cache_dir, job->id, ".brtrack", path, sizeof(path));
  snprintf(url, sizeof(url), "%s/tracks/%s", job->server, job->id);
  buffer b;
  bool ok = http_get(url, &b, why, sizeof(why));
  if (ok && !looks_like_track(&b)) {
    ok = false;
    snprintf(why, sizeof(why), "the server's answer is not a level");
  }
  if (ok && !write_whole(path, b.data, b.size)) {
    ok = false;
    snprintf(why, sizeof(why), "could not write %s", path);
  }
  free(b.data);
  if (!ok) {
    /* offline, or the server lost it: a copy downloaded before still opens */
    buffer cached;
    if (read_whole(path, &cached) && looks_like_track(&cached)) ok = true;
    free(cached.data);
  }
  if (ok && job->title[0]) {
    char title_path[1200];
    cache_file(job->cache_dir, job->id, ".title", title_path, sizeof(title_path));
    write_whole(title_path, job->title, strlen(job->title));
  }
  if (ok && job->code[0]) {
    char code_path[1200];
    cache_file(job->cache_dir, job->id, ".code", code_path, sizeof(code_path));
    write_whole(code_path, job->code, strlen(job->code));
  }
  lock();
  if (strcmp(g_open_id, job->id) == 0) {
    g_open_state = ok ? 2 : -1;
    if (!ok) snprintf(g_open_message, sizeof(g_open_message), "Could not download level %s: %s.", job->id, why);
  }
  unlock();
  free(job);
  THREAD_RETURN;
}

/* ---- share codes ------------------------------------------------------------------- */

/* MD5 (RFC 1321), for the game's code -> id rule below. */
void br_md5(const uint8_t *msg, size_t len, uint8_t out[16]) {
  static const uint32_t k[64] = {
      0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
      0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
      0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
      0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
      0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
      0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
      0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
      0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
  static const uint8_t r[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                                14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                4,  11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  const size_t padded = ((len + 8) / 64 + 1) * 64;
  uint8_t *m = (uint8_t *)calloc(padded, 1);
  if (!m) {
    memset(out, 0, 16);
    return;
  }
  memcpy(m, msg, len);
  m[len] = 0x80;
  const uint64_t bits = (uint64_t)len * 8u;
  for (int i = 0; i < 8; ++i) m[padded - 8 + (size_t)i] = (uint8_t)(bits >> (8 * i));
  for (size_t off = 0; off < padded; off += 64) {
    uint32_t w[16];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t)m[off + 4 * (size_t)i] | (uint32_t)m[off + 4 * (size_t)i + 1] << 8 |
             (uint32_t)m[off + 4 * (size_t)i + 2] << 16 | (uint32_t)m[off + 4 * (size_t)i + 3] << 24;
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 64; ++i) {
      uint32_t f;
      int g;
      if (i < 16) f = (b & c) | (~b & d), g = i;
      else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
      else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
      else f = c ^ (b | ~d), g = (7 * i) % 16;
      const uint32_t t = d;
      d = c;
      c = b;
      const uint32_t x = a + f + k[i] + w[g];
      b = b + ((x << r[i]) | (x >> (32 - r[i])));
      a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
  }
  free(m);
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) out[4 * i + j] = (uint8_t)(h[i] >> (8 * j));
}

/* The game's "search by code" (lb.f.c): a level's id is the upper-case hex MD5 of a fixed salt
 * followed by its 6-character share code, e.g. zt4c0h -> AA41661AF4D40EF44B0FCABA05ACE2BE. */
static void ucl_code_to_id(const char *code, char out[33]) {
  char text[64];
  const int n = snprintf(text, sizeof(text), "b869d9e6889f728cb9f5%s", code);
  uint8_t digest[16];
  br_md5((const uint8_t *)text, n > 0 ? (size_t)n : 0, digest);
  for (int i = 0; i < 16; ++i) snprintf(out + 2 * i, 3, "%02X", digest[i]);
}

/* ---- uploading --------------------------------------------------------------------- */

/* (a test build points this at a local server) */
#ifndef BR_UCL_UPLOAD_URL
#define BR_UCL_UPLOAD_URL "https://e.breaddevv.com/users/anonymous/tracks"
#endif

static int g_upload_state;
static char g_upload_text[256];

typedef struct upload_job {
  char url[256];
  size_t size;
  uint8_t bytes[];
} upload_job;

THREAD_FN(upload_thread) {
  upload_job *job = (upload_job *)arg;
  buffer answer = {0};
  char text[256] = "", why[CURL_ERROR_SIZE] = "";
  long status = 0;
  bool ok = false;
  CURL *curl = curl_easy_init();
  if (curl) {
    struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: binary/octet-stream");
    headers = curl_slist_append(headers, "Cache-Control: no-cache");
    curl_easy_setopt(curl, CURLOPT_URL, job->url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, (const char *)job->bytes);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)job->size);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, why);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &answer);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "frametee-bikerace/1.0");
    const CURLcode res = curl_easy_perform(curl);
    if (res == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    else snprintf(text, sizeof(text), "No connection: %.200s", why[0] ? why : curl_easy_strerror(res));
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
  }
  /* {"id":"<share code>","created_at":...} */
  const char *p = status == 200 && answer.data ? strstr((const char *)answer.data, "\"id\"") : NULL;
  p = p ? strchr(p + 4, '"') : NULL;
  if (p) {
    char code[16];
    json_string(p + 1, code, sizeof(code));
    ok = valid_id(code) && strlen(code) == 6;
    if (ok) snprintf(text, sizeof(text), "%s", code);
  }
  if (!ok && !text[0]) snprintf(text, sizeof(text), "The server did not take the level (HTTP %ld).", status);
  free(answer.data);
  free(job);
  lock();
  g_upload_state = ok ? 2 : -1;
  snprintf(g_upload_text, sizeof(g_upload_text), "%s", text);
  unlock();
  THREAD_RETURN;
}

static void ensure_ready(const ft_engine_api *engine);

bool br_ucl_upload(const ft_engine_api *engine, const void *bytes, size_t size, const char *overwrite) {
  ensure_ready(engine);
  lock();
  const bool busy = g_upload_state != 0;
  if (!busy) g_upload_state = 1;
  unlock();
  if (busy) return false;
  upload_job *job = (upload_job *)malloc(sizeof(*job) + size);
  if (job) {
    char id[33];
    if (overwrite) ucl_code_to_id(overwrite, id);
    snprintf(job->url, sizeof(job->url), "%s%s%s", BR_UCL_UPLOAD_URL, overwrite ? "/" : "", overwrite ? id : "");
    job->size = size;
    memcpy(job->bytes, bytes, size);
  }
  if (job && spawn(upload_thread, job)) return true;
  free(job);
  lock();
  g_upload_state = 0;
  unlock();
  return false;
}

int br_ucl_upload_poll(char *text, size_t size) {
  if (!g_ready) return 0;
  lock();
  const int state = g_upload_state;
  snprintf(text, size, "%s", state == 2 || state == -1 ? g_upload_text : "");
  if (state != 1) g_upload_state = 0;
  unlock();
  return state;
}

/* ---- UI thread ---------------------------------------------------------------------- */

/* The servers in the dropdown; any other is typed in. */
static const struct {
  const char *name, *address;
} kServers[] = {{"Normal", BR_UCL_GAME_SERVER}, {"BR Plus", BR_UCL_DEFAULT_SERVER}};
#define SERVER_COUNT ((int)(sizeof(kServers) / sizeof(kServers[0])))

/* Which of kServers an address is, with or without its "https://"; -1 for another one. */
static int known_server(const char *address) {
  const char *host = strstr(address, "://");
  host = host ? host + 3 : address;
  for (int i = 0; i < SERVER_COUNT; ++i)
    if (strcmp(host, strstr(kServers[i].address, "://") + 3) == 0) return i;
  return -1;
}

static void ensure_ready(const ft_engine_api *engine) {
  if (g_ready) return;
  g_ready = true;
  lock_init();
  curl_global_init(CURL_GLOBAL_DEFAULT);
  /* the cache directory, from a file path inside it */
  char probe[1024];
  engine->resolve_cache_path("ucl_server.txt", probe, sizeof(probe));
  snprintf(g_cache_dir, sizeof(g_cache_dir), "%s", probe);
  char *slash = strrchr(g_cache_dir, '/'), *back = strrchr(g_cache_dir, '\\');
  if (back && (!slash || back > slash)) slash = back;
  if (slash) *slash = 0;
  snprintf(g_server, sizeof(g_server), "%s", BR_UCL_DEFAULT_SERVER);
  buffer b;
  if (read_whole(probe, &b)) {
    char *s = (char *)b.data;
    while (*s && isspace((unsigned char)*s)) ++s;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    const int known = known_server(s);
    if (n) snprintf(g_server, sizeof(g_server), "%s", known >= 0 ? kServers[known].address : s);
    free(b.data);
  }
  g_server_typed = known_server(g_server) < 0;
  snprintf(g_server_edit, sizeof(g_server_edit), "%s", g_server);
}

static void release_entries(const ft_engine_api *engine) {
  for (int i = 0; i < g_count; ++i) {
    ucl_entry *e = &g_entries[i];
    if (e->texture_id && engine->imgui_texture_release) engine->imgui_texture_release(e->texture_id);
    if (e->texture && engine->texture_destroy) engine->texture_destroy(e->texture);
    free(e->pixels);
    memset(e, 0, sizeof(*e));
  }
  g_count = 0;
}

static void start_list(const ft_engine_api *engine) {
  list_job *job = (list_job *)calloc(1, sizeof(*job));
  lock();
  ++g_generation;
  release_entries(engine);
  g_list_state = 1;
  snprintf(g_list_message, sizeof(g_list_message), "Loading the featured levels...");
  if (job) job->generation = g_generation;
  unlock();
  if (!job) return;
  snprintf(job->server, sizeof(job->server), "%s", g_server);
  snprintf(job->cache_dir, sizeof(job->cache_dir), "%s", g_cache_dir);
  if (!spawn(list_thread, job)) {
    free(job);
    lock();
    g_list_state = -1;
    snprintf(g_list_message, sizeof(g_list_message), "Could not start the download.");
    unlock();
  }
}

static void start_open(const char *id, const char *title, const char *code) {
  open_job *job = (open_job *)calloc(1, sizeof(*job));
  if (!job) return;
  snprintf(job->id, sizeof(job->id), "%s", id);
  snprintf(job->title, sizeof(job->title), "%s", title ? title : "");
  snprintf(job->code, sizeof(job->code), "%s", code ? code : "");
  snprintf(job->server, sizeof(job->server), "%s", g_server);
  snprintf(job->cache_dir, sizeof(job->cache_dir), "%s", g_cache_dir);
  lock();
  snprintf(g_open_id, sizeof(g_open_id), "%s", id);
  snprintf(g_open_title, sizeof(g_open_title), "%s", title ? title : "");
  g_open_state = 1;
  g_open_message[0] = 0;
  unlock();
  if (!spawn(open_thread, job)) {
    free(job);
    lock();
    g_open_state = -1;
    snprintf(g_open_message, sizeof(g_open_message), "Could not start the download.");
    unlock();
  }
}

static void set_server(const char *server) {
  char s[512];
  snprintf(s, sizeof(s), "%s", server);
  size_t n = strlen(s);
  while (n && (s[n - 1] == '/' || isspace((unsigned char)s[n - 1]))) s[--n] = 0;
  if (!n) snprintf(s, sizeof(s), "%s", BR_UCL_DEFAULT_SERVER);
  const int known = known_server(s);
  if (known >= 0) snprintf(s, sizeof(s), "%s", kServers[known].address);
  snprintf(g_server, sizeof(g_server), "%s", s);
  snprintf(g_server_edit, sizeof(g_server_edit), "%s", s);
  char path[1200];
  snprintf(path, sizeof(path), "%s/ucl_server.txt", g_cache_dir);
  write_whole(path, g_server, strlen(g_server));
}

void br_ucl_browser(const ft_engine_api *engine) {
  if (!engine || !engine->resolve_cache_path) return;
  ensure_ready(engine);

  int list_state;
  lock();
  list_state = g_list_state;
  /* thumbnails decoded by the thread become textures here */
  for (int i = 0; i < g_count; ++i) {
    ucl_entry *e = &g_entries[i];
    if (e->thumb_state != 2) continue;
    e->thumb_state = -1;
    if (e->pixels && engine->texture_create) {
      ft_texture_desc td = {sizeof(td), e->pixels, (uint32_t)e->w, (uint32_t)e->h, 1, FT_TEXTURE_RGBA8, true, true, false};
      e->texture = engine->texture_create(&td);
      if (e->texture && engine->imgui_texture_id) e->texture_id = engine->imgui_texture_id(e->texture);
      if (e->texture_id) e->thumb_state = 3;
    }
    free(e->pixels);
    e->pixels = NULL;
  }
  /* a downloaded level opens */
  char open_now[UCL_ID_MAX + 1] = "";
  if (g_open_state == 2) {
    snprintf(open_now, sizeof(open_now), "%s", g_open_id);
    g_open_state = 0;
  }
  unlock();
  if (list_state == 0) start_list(engine);
  if (open_now[0]) {
    char level[96];
    snprintf(level, sizeof(level), "bikerace:" BR_UCL_ID_PREFIX "%s", open_now);
    engine->request_level(level);
  }

  /* open by id */
  igSetNextItemWidth(240.f);
  const bool id_entered = igInputText("Code or ID", g_id_edit, sizeof(g_id_edit), ImGuiInputTextFlags_EnterReturnsTrue, NULL, NULL);
  if (igIsItemHovered(0))
    igSetTooltip("A level's 6-character share code (like zt4c0h), as the game's \"search by code\" takes it,\n"
                 "or its 32-character ID. Press Enter or Open.");
  igSameLine(0.f, 8.f);

  /* the server the code and the lists below are looked up on */
  const int server = g_server_typed ? -1 : known_server(g_server);
  igSetNextItemWidth(110.f);
  if (igBeginCombo("##server", server >= 0 ? kServers[server].name : "Custom", 0)) {
    for (int i = 0; i < SERVER_COUNT; ++i) {
      if (igSelectable_Bool(kServers[i].name, i == server, 0, (ImVec2_c){0.f, 0.f}) && i != server) {
        g_server_typed = false;
        set_server(kServers[i].address);
        start_list(engine);
      }
      if (igIsItemHovered(0)) igSetTooltip("%s", kServers[i].address);
    }
    if (igSelectable_Bool("Custom", server < 0, 0, (ImVec2_c){0.f, 0.f})) g_server_typed = true;
    if (igIsItemHovered(0)) igSetTooltip("Type the address of another level server.");
    igEndCombo();
  } else if (igIsItemHovered(0)) {
    igSetTooltip("%s", g_server);
  }
  igSameLine(0.f, 8.f);
  lock();
  const int open_state = g_open_state;
  char open_message[256], open_id[UCL_ID_MAX + 1];
  snprintf(open_message, sizeof(open_message), "%s", g_open_message);
  snprintf(open_id, sizeof(open_id), "%s", g_open_id);
  char list_message[256];
  snprintf(list_message, sizeof(list_message), "%s", g_list_message);
  unlock();
  if (open_state == 1) igBeginDisabled(true);
  if (igButton("Open", (ImVec2_c){0.f, 0.f}) || (id_entered && open_state != 1)) {
    char typed[96];
    size_t n = 0;
    for (const char *c = g_id_edit; *c && n + 1 < sizeof(typed); ++c)
      if (!isspace((unsigned char)*c)) typed[n++] = *c;
    typed[n] = 0;
    char id[96], code[8] = "";
    if (n == 6 && valid_id(typed)) {
      /* a share code, as the game's "search by code" takes it */
      for (size_t i = 0; i < 6; ++i) code[i] = (char)tolower((unsigned char)typed[i]);
      code[6] = 0;
      ucl_code_to_id(code, id);
    } else {
      for (size_t i = 0; i <= n; ++i) id[i] = (char)toupper((unsigned char)typed[i]);
    }
    if (valid_id(id)) {
      /* the title only if the server gave one; the code is kept on its own */
      start_open(id, br_ucl_title(id), code[0] ? code : NULL);
    } else {
      lock();
      g_open_state = -1;
      snprintf(g_open_message, sizeof(g_open_message),
               "That is not a level code or ID (a 6-character code like zt4c0h, or an ID like 35DCE6E518CC265A9C0761920E2CC975).");
      unlock();
    }
  }
  if (open_state == 1) igEndDisabled();
  igSameLine(0.f, 8.f);
  bool refresh = igButton("Refresh", (ImVec2_c){0.f, 0.f});
  if (igIsItemHovered(0)) igSetTooltip("Load the featured levels below again.");
  if (g_server_typed) {
    igSetNextItemWidth(500.f);
    if (igInputText("Server", g_server_edit, sizeof(g_server_edit), ImGuiInputTextFlags_EnterReturnsTrue, NULL, NULL)) refresh = true;
    if (igIsItemHovered(0)) igSetTooltip("The level server's address, laid out like the game's. Press Enter to use it.");
    /* typed and left without Enter: used all the same */
    if (igIsItemDeactivatedAfterEdit()) refresh = true;
  }
  if (refresh) {
    if (g_server_typed) set_server(g_server_edit);
    start_list(engine);
  }
  if (open_state == 1) igTextDisabled("Downloading level %s...", open_id);
  else if (open_state == -1 && open_message[0]) igTextColored((ImVec4_c){1.0f, 0.45f, 0.4f, 1.0f}, "%s", open_message);
  igTextDisabled("%s", list_message);
  igSpacing();

  /* the featured levels */
  if (!igBeginChild_Str("br_ucl_list", (ImVec2_c){0.f, 0.f}, 0, 0)) {
    igEndChild();
    return;
  }
  const float thumb_w = 200.f, thumb_h = 112.f, gap = 8.f;
  char clicked_id[UCL_ID_MAX + 1] = "", clicked_title[128] = "";
  lock();
  int shown_list = -1;
  for (int i = 0; i < g_count; ++i) {
    ucl_entry *e = &g_entries[i];
    if (e->list != shown_list) {
      shown_list = e->list;
      if (i > 0) igNewLine();
      igSeparatorText(kListName[e->list]);
    }
    igPushID_Int(i);
    if (igInvisibleButton("ucl", (ImVec2_c){thumb_w, thumb_h}, 0) && open_state != 1) {
      /* opened after the lock is let go (start_open takes it) */
      snprintf(clicked_id, sizeof(clicked_id), "%s", e->id);
      snprintf(clicked_title, sizeof(clicked_title), "%s", e->title);
    }
    const bool hovered = igIsItemHovered(0);
    const ImVec2_c lo = igGetItemRectMin(), hi = igGetItemRectMax();
    ImDrawList *dl = igGetWindowDrawList();
    ImDrawList_AddRectFilled(dl, lo, hi, igGetColorU32_Vec4((ImVec4_c){0.1f, 0.1f, 0.12f, 1.f}), 4.f, 0);
    if (e->thumb_state == 3 && e->w > 0 && e->h > 0) {
      /* fit the picture inside the tile */
      const float scale = (thumb_w / (float)e->w) < (thumb_h / (float)e->h) ? thumb_w / (float)e->w : thumb_h / (float)e->h;
      const float w = (float)e->w * scale, h = (float)e->h * scale;
      const ImVec2_c a = {lo.x + (thumb_w - w) * .5f, lo.y + (thumb_h - h) * .5f};
      const ImTextureRef_c ref = {._TexData = NULL, ._TexID = (ImTextureID)e->texture_id};
      ImDrawList_AddImage(dl, ref, a, (ImVec2_c){a.x + w, a.y + h}, (ImVec2_c){0.f, 0.f}, (ImVec2_c){1.f, 1.f}, 0xFFFFFFFFu);
    } else {
      ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + 8.f, lo.y + thumb_h * .5f - 8.f}, igGetColorU32_Vec4((ImVec4_c){.6f, .6f, .6f, 1.f}),
                              e->thumb_state == -1 ? "no picture" : "loading...", NULL);
    }
    /* the title on a dark band along the bottom */
    const char *title = e->title[0] ? e->title : e->id;
    ImDrawList_AddRectFilled(dl, (ImVec2_c){lo.x, hi.y - 22.f}, hi, igGetColorU32_Vec4((ImVec4_c){0.f, 0.f, 0.f, .6f}), 4.f, 0);
    ImDrawList_AddText_Vec2(dl, (ImVec2_c){lo.x + 6.f, hi.y - 19.f}, 0xFFFFFFFFu, title, NULL);
    ImDrawList_AddRect(dl, lo, hi, hovered ? 0xFFFFFFFFu : igGetColorU32_Vec4((ImVec4_c){.35f, .35f, .4f, 1.f}), 4.f, 0, hovered ? 2.f : 1.f);
    if (hovered) igSetTooltip("%s\n%s", title, e->id);
    igPopID();
    const bool last_in_list = i + 1 >= g_count || g_entries[i + 1].list != e->list;
    if (!last_in_list) {
      igSameLine(0.f, gap);
      if (igGetContentRegionAvail().x < thumb_w) igNewLine();
    }
  }
  unlock();
  igEndChild();
  if (clicked_id[0]) start_open(clicked_id, clicked_title, NULL);
}

bool br_ucl_level_file(const ft_engine_api *engine, const char *id, char *out, size_t out_size) {
  if (!engine || !id || strncmp(id, BR_UCL_ID_PREFIX, strlen(BR_UCL_ID_PREFIX)) != 0 || !engine->resolve_cache_path) return false;
  char rel[128];
  snprintf(rel, sizeof(rel), "ucl_%s.brtrack", id + strlen(BR_UCL_ID_PREFIX));
  engine->resolve_cache_path(rel, out, out_size);
  /* a level can open (from a project) before the browser has run: br_ucl_title reads from here */
  if (!g_cache_dir[0]) {
    snprintf(g_cache_dir, sizeof(g_cache_dir), "%s", out);
    char *slash = strrchr(g_cache_dir, '/'), *back = strrchr(g_cache_dir, '\\');
    if (back && (!slash || back > slash)) slash = back;
    if (slash) *slash = 0;
  }
  return true;
}

const char *br_ucl_title(const char *id) {
  static char title[128];
  if (!id) return NULL;
  if (strncmp(id, BR_UCL_ID_PREFIX, strlen(BR_UCL_ID_PREFIX)) == 0) id += strlen(BR_UCL_ID_PREFIX);
  title[0] = 0;
  if (g_ready) {
    lock();
    for (int i = 0; i < g_count; ++i)
      if (strcmp(g_entries[i].id, id) == 0 && g_entries[i].title[0]) {
        snprintf(title, sizeof(title), "%s", g_entries[i].title);
        break;
      }
    unlock();
  }
  if (!title[0] && g_cache_dir[0]) {
    char path[1200];
    cache_file(g_cache_dir, id, ".title", path, sizeof(path));
    buffer b;
    if (read_whole(path, &b)) {
      snprintf(title, sizeof(title), "%s", (const char *)b.data);
      free(b.data);
    }
  }
  return title[0] ? title : NULL;
}

void br_ucl_shutdown(const ft_engine_api *engine) {
  if (!g_ready || !engine) return;
  lock();
  ++g_generation; /* any thread still running drops its results */
  release_entries(engine);
  g_list_state = 0;
  unlock();
}

/* A UCL's share code: the one it was opened by, or its title when that is the code (the default
 * server titles its levels by code). Either is checked against the id with the game's rule. */
const char *br_ucl_code(const char *id) {
  static char code[8];
  if (!id) return NULL;
  if (strncmp(id, BR_UCL_ID_PREFIX, strlen(BR_UCL_ID_PREFIX)) == 0) id += strlen(BR_UCL_ID_PREFIX);
  char candidates[2][8] = {"", ""};
  const char *title = br_ucl_title(id);
  if (title && strlen(title) == 6) snprintf(candidates[0], sizeof(candidates[0]), "%s", title);
  if (g_cache_dir[0]) {
    char path[1200];
    cache_file(g_cache_dir, id, ".code", path, sizeof(path));
    buffer b;
    if (read_whole(path, &b)) {
      if (b.size == 6) snprintf(candidates[1], sizeof(candidates[1]), "%s", (const char *)b.data);
      free(b.data);
    }
  }
  for (int c = 0; c < 2; ++c) {
    if (!candidates[c][0] || !valid_id(candidates[c])) continue;
    for (int i = 0; i < 6; ++i) code[i] = (char)tolower((unsigned char)candidates[c][i]);
    code[6] = 0;
    char expect[33];
    ucl_code_to_id(code, expect);
    if (strcmp(expect, id) == 0) return code;
  }
  return NULL;
}
