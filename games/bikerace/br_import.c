/* Bike Race track import from the user's own APK (see br_import.h).
 *
 * Pieces, in order:
 *   zip     - the APK (and a .apks/.xapk bundle of APKs) is a zip; entries are stored or deflated
 *   dex     - the game's compiled code: classes, fields, methods, code items
 *   vm      - a Dalvik interpreter with just enough of the Java library for the level builders
 *   import  - runs the game's world loader for every world and writes each level as a .brtrack
 *   icon    - the launcher icon, framed as the picker thumbnail
 *
 * The interpreter is general (it runs whatever bytecode it is given), so the game's code decides
 * what the levels are. Calls that leave the level code for the platform (Android, Firebase remote
 * config, logging) get neutral answers: no value, false, zero, which is what the game falls back
 * to when those services are unavailable.
 */
#include "br_import.h"

#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define br_mkdir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define br_mkdir(p) mkdir((p), 0755)
#endif

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "stb_image.h"

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"

/* ============================================================================================
 * errors
 * ============================================================================================ */

static char g_err[512];

static void set_err(const char *fmt, ...) {
  if (g_err[0]) return; /* keep the first (root) cause */
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g_err, sizeof(g_err), fmt, ap);
  va_end(ap);
}

/* ============================================================================================
 * zip
 * ============================================================================================ */

typedef struct zip_entry {
  char *name;
  uint32_t method, csize, usize, local_off;
} zip_entry;

typedef struct zip {
  uint8_t *data;
  size_t size;
  bool owns;
  zip_entry *e;
  int count;
} zip;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static bool zip_open_mem(zip *z, uint8_t *data, size_t size, bool owns) {
  memset(z, 0, sizeof(*z));
  z->data = data;
  z->size = size;
  z->owns = owns;
  if (size < 22) return false;
  size_t eocd = 0;
  bool found = false;
  for (size_t i = size - 22 + 1; i-- > 0 && size - i < 65536 + 22;) {
    if (rd32(data + i) == 0x06054b50) {
      eocd = i;
      found = true;
      break;
    }
  }
  if (!found) return false;
  const uint32_t count = rd16(data + eocd + 10), cd_off = rd32(data + eocd + 16);
  if (cd_off >= size) return false;
  z->e = (zip_entry *)calloc(count ? count : 1, sizeof(zip_entry));
  if (!z->e) return false;
  size_t p = cd_off;
  for (uint32_t i = 0; i < count; ++i) {
    if (p + 46 > size || rd32(data + p) != 0x02014b50) break;
    zip_entry *e = &z->e[z->count];
    e->method = rd16(data + p + 10);
    e->csize = rd32(data + p + 20);
    e->usize = rd32(data + p + 24);
    const uint32_t nlen = rd16(data + p + 28), xlen = rd16(data + p + 30), clen = rd16(data + p + 32);
    e->local_off = rd32(data + p + 42);
    if (p + 46 + nlen > size) break;
    e->name = (char *)malloc(nlen + 1);
    if (!e->name) break;
    memcpy(e->name, data + p + 46, nlen);
    e->name[nlen] = 0;
    z->count++;
    p += 46 + nlen + xlen + clen;
  }
  return z->count > 0;
}

static void zip_close(zip *z) {
  for (int i = 0; i < z->count; ++i) free(z->e[i].name);
  free(z->e);
  if (z->owns) free(z->data);
  memset(z, 0, sizeof(*z));
}

static const zip_entry *zip_find(const zip *z, const char *name) {
  for (int i = 0; i < z->count; ++i)
    if (strcmp(z->e[i].name, name) == 0) return &z->e[i];
  return NULL;
}

/* The entry's bytes, malloc'd, with ZIP_PAD zero bytes after them. */
#define ZIP_PAD 16
static uint8_t *zip_read(const zip *z, const zip_entry *e, size_t *out_size) {
  const size_t lo = e->local_off;
  if (lo + 30 > z->size || rd32(z->data + lo) != 0x04034b50) return NULL;
  const size_t start = lo + 30 + rd16(z->data + lo + 26) + rd16(z->data + lo + 28);
  if (start + e->csize > z->size) return NULL;
  /* a stored entry is its own bytes, so it cannot be bigger than what the zip holds for it */
  if (e->method == 0 && e->usize > e->csize) return NULL;
  if (e->csize > INT_MAX || e->usize > INT_MAX) return NULL;
  if (e->method == 0) {
    uint8_t *out = (uint8_t *)calloc((size_t)e->usize + ZIP_PAD, 1);
    if (!out) return NULL;
    memcpy(out, z->data + start, e->usize);
    *out_size = e->usize;
    return out;
  }
  if (e->method != 8) return NULL;
  uint8_t *out = (uint8_t *)calloc((size_t)e->usize + ZIP_PAD, 1);
  if (!out) return NULL;
  const int n = stbi_zlib_decode_noheader_buffer((char *)out, (int)e->usize, (const char *)z->data + start, (int)e->csize);
  if (n < 0 || (uint32_t)n != e->usize) {
    free(out);
    return NULL;
  }
  *out_size = e->usize;
  return out;
}

static uint8_t *read_file(const char *path, size_t *size) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = n > 0 ? (uint8_t *)malloc((size_t)n) : NULL;
  if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    buf = NULL;
  }
  fclose(f);
  *size = buf ? (size_t)n : 0;
  return buf;
}

/* ============================================================================================
 * dex
 * ============================================================================================ */

typedef struct dex {
  const uint8_t *d;
  size_t n;
  uint32_t str_n, str_off, type_n, type_off, proto_n, proto_off, field_n, field_off, meth_n, meth_off, cls_n, cls_off;
  /* lazily filled caches */
  struct obj **strings; /* interned String objects */
  struct field **fields;
  struct method **methods;
  char **meth_sig; /* "(IF)V" per method id */
} dex;

static uint32_t uleb(const uint8_t **p) {
  uint32_t r = 0;
  int shift = 0;
  uint8_t b;
  do {
    b = *(*p)++;
    r |= (uint32_t)(b & 0x7f) << shift;
    shift += 7;
  } while ((b & 0x80) && shift < 35);
  return r;
}

static int32_t sleb(const uint8_t **p) {
  int32_t r = 0;
  int shift = 0;
  uint8_t b;
  do {
    b = *(*p)++;
    r |= (int32_t)(b & 0x7f) << shift;
    shift += 7;
  } while (b & 0x80);
  if (shift < 32 && (b & 0x40)) r |= -(1 << shift);
  return r;
}

/* true if [off, off + len) is inside the dex file */
static bool dex_has(const dex *x, uint64_t off, uint64_t len) { return off <= x->n && len <= x->n - off; }

/* a code item whose instructions and try table fit in the file */
static bool dex_code_ok(const dex *x, uint32_t off) {
  if (!off || !dex_has(x, off, 16)) return false;
  const uint8_t *ci = x->d + off;
  const uint64_t units = rd32(ci + 12), tries = rd16(ci + 6);
  return dex_has(x, (uint64_t)off + 16, units * 2 + (units & 1) * 2 + tries * 8);
}

static bool dex_open(dex *x, const uint8_t *d, size_t n) {
  memset(x, 0, sizeof(*x));
  if (n < 0x70 || memcmp(d, "dex\n", 4) != 0) return false;
  x->d = d;
  x->n = n;
  x->str_n = rd32(d + 0x38), x->str_off = rd32(d + 0x3c);
  x->type_n = rd32(d + 0x40), x->type_off = rd32(d + 0x44);
  x->proto_n = rd32(d + 0x48), x->proto_off = rd32(d + 0x4c);
  x->field_n = rd32(d + 0x50), x->field_off = rd32(d + 0x54);
  x->meth_n = rd32(d + 0x58), x->meth_off = rd32(d + 0x5c);
  x->cls_n = rd32(d + 0x60), x->cls_off = rd32(d + 0x64);
  if (!dex_has(x, x->str_off, (uint64_t)x->str_n * 4) || !dex_has(x, x->type_off, (uint64_t)x->type_n * 4) ||
      !dex_has(x, x->proto_off, (uint64_t)x->proto_n * 12) || !dex_has(x, x->field_off, (uint64_t)x->field_n * 8) ||
      !dex_has(x, x->meth_off, (uint64_t)x->meth_n * 8) || !dex_has(x, x->cls_off, (uint64_t)x->cls_n * 32))
    return false;
  x->strings = (struct obj **)calloc(x->str_n + 1, sizeof(void *));
  x->fields = (struct field **)calloc(x->field_n + 1, sizeof(void *));
  x->methods = (struct method **)calloc(x->meth_n + 1, sizeof(void *));
  x->meth_sig = (char **)calloc(x->meth_n + 1, sizeof(char *));
  return x->strings && x->fields && x->methods && x->meth_sig;
}

/* A string's MUTF-8 bytes (dex strings are NUL-terminated MUTF-8). */
static const char *dex_str(const dex *x, uint32_t idx) {
  if (idx >= x->str_n) return "";
  const uint32_t off = rd32(x->d + x->str_off + idx * 4);
  if (off >= x->n) return "";
  const uint8_t *p = x->d + off;
  uleb(&p);
  if (p >= x->d + x->n || !memchr(p, 0, (size_t)(x->d + x->n - p))) return "";
  return (const char *)p;
}

static const char *dex_type(const dex *x, uint32_t idx) {
  if (idx >= x->type_n) return "";
  return dex_str(x, rd32(x->d + x->type_off + idx * 4));
}

static const char *proto_shorty(const dex *x, uint32_t proto) {
  return proto < x->proto_n ? dex_str(x, rd32(x->d + x->proto_off + proto * 12)) : "";
}

/* return type of a proto */
static const char *proto_ret(const dex *x, uint32_t proto) {
  return proto < x->proto_n ? dex_type(x, rd32(x->d + x->proto_off + proto * 12 + 4)) : "";
}

/* offset of a proto's parameter list, or 0 if it has none (or a bad one) */
static uint32_t proto_list(const dex *x, uint32_t proto) {
  if (proto >= x->proto_n) return 0;
  const uint32_t off = rd32(x->d + x->proto_off + proto * 12 + 8);
  if (!off || !dex_has(x, off, 4) || !dex_has(x, (uint64_t)off + 4, (uint64_t)rd32(x->d + off) * 2)) return 0;
  return off;
}

/* "(params)ret" for a proto. malloc'd. */
static char *proto_sig(const dex *x, uint32_t proto) {
  const char *ret = proto_ret(x, proto);
  const uint32_t params = proto_list(x, proto);
  size_t len = strlen(ret) + 3;
  uint32_t count = 0;
  const uint8_t *list = NULL;
  if (params) {
    list = x->d + params;
    count = rd32(list);
    for (uint32_t i = 0; i < count; ++i) len += strlen(dex_type(x, rd16(list + 4 + i * 2)));
  }
  char *s = (char *)malloc(len);
  if (!s) return NULL;
  char *o = s;
  *o++ = '(';
  for (uint32_t i = 0; i < count; ++i) {
    const char *t = dex_type(x, rd16(list + 4 + i * 2));
    const size_t l = strlen(t);
    memcpy(o, t, l);
    o += l;
  }
  *o++ = ')';
  strcpy(o, ret);
  return s;
}

/* ============================================================================================
 * vm: values, objects, classes
 * ============================================================================================ */

typedef struct obj obj;
typedef struct cls cls;

typedef union slot {
  int32_t i;
  uint32_t u;
  float f;
  int64_t j;
  double d;
  obj *l;
} slot;

#define SETI(s, v) ((s).j = (int64_t)(uint32_t)(v))
/* The value is read before the slot is cleared: source and destination may be one register. */
#define SETF(s, v) do { const float setf_v_ = (v); (s).j = 0; (s).f = setf_v_; } while (0)

enum kind { K_PLAIN, K_ARRAY, K_STRING, K_SB, K_LIST, K_MAP, K_ITER, K_BOX, K_ENUM, K_THROWABLE, K_BUFFER };

typedef struct field {
  cls *owner;
  const char *name, *type;
  bool is_static;
  int index; /* instance: slot index */
  slot value; /* static */
} field;

typedef struct method {
  cls *owner;
  const char *name;
  char *sig;
  const char *shorty;
  uint32_t access;
  const uint8_t *code; /* code_item, NULL for abstract/native */
  dex *x;
} method;

struct cls {
  const char *desc;
  dex *x;
  uint32_t def; /* class_def index */
  cls *super;
  const char **ifaces;
  int iface_n;
  int state; /* 0 loaded, 1 initializing, 2 initialized */
  bool native;
  int kind; /* native payload kind for instances (from the nearest library ancestor) */
  field *sf, *inf; /* static, own instance fields */
  int sf_n, inf_n;
  int slots; /* instance slots including supers */
  method *m;
  int m_n;
};

struct obj {
  cls *c;
  int kind;
  /* arrays */
  char elem;
  int32_t len;
  void *data;
  /* library payloads */
  union {
    struct { uint16_t *s; int32_t n; } str;
    struct { obj **v; int32_t n, cap; } list; /* K_LIST, K_SB (as chars in str) */
    struct { obj **k, **v; int32_t n, cap; } map;
    struct { obj *list; int32_t pos; } iter;
    struct { char t; slot v; } box;
    struct { obj *name; int32_t ordinal; } en;
    struct { obj *msg; } thr;
    struct { obj *arr; int32_t pos; bool little; } buf;
  } p;
  slot *f; /* instance fields */
};

typedef struct vm {
  dex *dexes;
  int dex_n;
  /* class table: open addressing on descriptor */
  cls **tab;
  size_t tab_cap;
  /* descriptor -> (dex, def) index for classes present in dex */
  struct { const char *desc; int dex; uint32_t def; } *idx;
  size_t idx_cap;
  obj *exc; /* pending exception */
  uint64_t budget;
  int depth;
} vm;

static vm *V;

static obj *byte_order(bool little);

/* BR_IMPORT_TRACE=1 logs throws and library calls answered with defaults (to support a new version). */
static bool br_trace(void) {
  static int on = -1;
  if (on < 0) on = getenv("BR_IMPORT_TRACE") != NULL;
  return on != 0;
}

/* Memory the interpreter has taken during this import. Game code that keeps allocating is stopped
 * at BR_ALLOC_CAP (see run()), so a misbehaving class cannot take the whole machine down. */
#define BR_ALLOC_CAP ((size_t)1 << 30)
#define BR_ARRAY_CAP ((size_t)64 << 20) /* bytes in one array */
static size_t g_alloc_total;
static size_t g_alloc_limit = BR_ALLOC_CAP; /* lowered around risky calls (see bike_call) */

static void *zalloc(size_t n) {
  g_alloc_total += n;
  void *p = calloc(1, n ? n : 1);
  if (!p) {
    fprintf(stderr, "br_import: out of memory\n");
    abort();
  }
  return p;
}

static uint64_t hash_str(const char *s) {
  uint64_t h = 1469598103934665603ull;
  while (*s) h = (h ^ (uint8_t)*s++) * 1099511628211ull;
  return h;
}

static void idx_add(const char *desc, int dexi, uint32_t def) {
  size_t i = hash_str(desc) & (V->idx_cap - 1);
  while (V->idx[i].desc) {
    if (strcmp(V->idx[i].desc, desc) == 0) return; /* first definition wins, as the loader does */
    i = (i + 1) & (V->idx_cap - 1);
  }
  V->idx[i].desc = desc;
  V->idx[i].dex = dexi;
  V->idx[i].def = def;
}

static bool idx_find(const char *desc, int *dexi, uint32_t *def) {
  size_t i = hash_str(desc) & (V->idx_cap - 1);
  while (V->idx[i].desc) {
    if (strcmp(V->idx[i].desc, desc) == 0) {
      *dexi = V->idx[i].dex;
      *def = V->idx[i].def;
      return true;
    }
    i = (i + 1) & (V->idx_cap - 1);
  }
  return false;
}

static cls *tab_get(const char *desc) {
  size_t i = hash_str(desc) & (V->tab_cap - 1);
  while (V->tab[i]) {
    if (strcmp(V->tab[i]->desc, desc) == 0) return V->tab[i];
    i = (i + 1) & (V->tab_cap - 1);
  }
  return NULL;
}

static void tab_put(cls *c) {
  size_t i = hash_str(c->desc) & (V->tab_cap - 1);
  while (V->tab[i]) i = (i + 1) & (V->tab_cap - 1);
  V->tab[i] = c;
}

/* Library classes: what their instances carry, and their place in the hierarchy. */
static const struct {
  const char *desc, *super;
  int kind;
} kLib[] = {
    {"Ljava/lang/Object;", NULL, K_PLAIN},
    {"Ljava/lang/String;", "Ljava/lang/Object;", K_STRING},
    {"Ljava/lang/StringBuilder;", "Ljava/lang/Object;", K_SB},
    {"Ljava/lang/StringBuffer;", "Ljava/lang/Object;", K_SB},
    {"Ljava/util/AbstractList;", "Ljava/lang/Object;", K_LIST},
    {"Ljava/util/ArrayList;", "Ljava/util/AbstractList;", K_LIST},
    {"Ljava/util/LinkedList;", "Ljava/util/AbstractList;", K_LIST},
    {"Ljava/util/Vector;", "Ljava/util/AbstractList;", K_LIST},
    {"Ljava/util/TreeSet;", "Ljava/util/AbstractList;", K_LIST},
    {"Ljava/util/HashSet;", "Ljava/util/AbstractList;", K_LIST},
    {"Ljava/util/LinkedHashSet;", "Ljava/util/AbstractList;", K_LIST},
    {"Ljava/util/HashMap;", "Ljava/lang/Object;", K_MAP},
    {"Ljava/util/LinkedHashMap;", "Ljava/util/HashMap;", K_MAP},
    {"Ljava/util/EnumMap;", "Ljava/util/HashMap;", K_MAP},
    {"Ljava/util/TreeMap;", "Ljava/util/HashMap;", K_MAP},
    {"Ljava/util/Hashtable;", "Ljava/util/HashMap;", K_MAP},
    {"Ljava/util/concurrent/ConcurrentHashMap;", "Ljava/util/HashMap;", K_MAP},
    {"Lbr/Iterator;", "Ljava/lang/Object;", K_ITER},
    {"Ljava/lang/Number;", "Ljava/lang/Object;", K_BOX},
    {"Ljava/lang/Float;", "Ljava/lang/Number;", K_BOX},
    {"Ljava/lang/Integer;", "Ljava/lang/Number;", K_BOX},
    {"Ljava/lang/Double;", "Ljava/lang/Number;", K_BOX},
    {"Ljava/lang/Long;", "Ljava/lang/Number;", K_BOX},
    {"Ljava/lang/Short;", "Ljava/lang/Number;", K_BOX},
    {"Ljava/lang/Byte;", "Ljava/lang/Number;", K_BOX},
    {"Ljava/lang/Boolean;", "Ljava/lang/Object;", K_BOX},
    {"Ljava/lang/Character;", "Ljava/lang/Object;", K_BOX},
    {"Ljava/lang/Enum;", "Ljava/lang/Object;", K_ENUM},
    {"Ljava/lang/Throwable;", "Ljava/lang/Object;", K_THROWABLE},
    {"Ljava/lang/Exception;", "Ljava/lang/Throwable;", K_THROWABLE},
    {"Ljava/lang/Error;", "Ljava/lang/Throwable;", K_THROWABLE},
    {"Ljava/lang/RuntimeException;", "Ljava/lang/Exception;", K_THROWABLE},
    {"Ljava/lang/IllegalStateException;", "Ljava/lang/RuntimeException;", K_THROWABLE},
    {"Ljava/lang/IllegalArgumentException;", "Ljava/lang/RuntimeException;", K_THROWABLE},
    {"Ljava/lang/NumberFormatException;", "Ljava/lang/IllegalArgumentException;", K_THROWABLE},
    {"Ljava/lang/NullPointerException;", "Ljava/lang/RuntimeException;", K_THROWABLE},
    {"Ljava/lang/ArithmeticException;", "Ljava/lang/RuntimeException;", K_THROWABLE},
    {"Ljava/lang/ClassCastException;", "Ljava/lang/RuntimeException;", K_THROWABLE},
    {"Ljava/lang/IndexOutOfBoundsException;", "Ljava/lang/RuntimeException;", K_THROWABLE},
    {"Ljava/lang/ArrayIndexOutOfBoundsException;", "Ljava/lang/IndexOutOfBoundsException;", K_THROWABLE},
    {"Ljava/lang/UnsupportedOperationException;", "Ljava/lang/RuntimeException;", K_THROWABLE},
    {"Ljava/io/IOException;", "Ljava/lang/Exception;", K_THROWABLE},
    {"Ljava/nio/ByteBuffer;", "Ljava/lang/Object;", K_BUFFER},
};

/* Interfaces library classes implement, for instance-of. */
static const char *const kListIfaces[] = {"Ljava/util/List;", "Ljava/util/Collection;", "Ljava/lang/Iterable;", "Ljava/util/RandomAccess;"};
static const char *const kMapIfaces[] = {"Ljava/util/Map;"};

static cls *find_class(const char *desc);

static void parse_class(cls *c) {
  dex *x = c->x;
  const uint8_t *cd = x->d + x->cls_off + c->def * 32;
  const uint32_t super_idx = rd32(cd + 8), ifaces_off = rd32(cd + 12), data_off = rd32(cd + 24), static_off = rd32(cd + 28);
  if (super_idx != 0xffffffffu) c->super = find_class(dex_type(x, super_idx));
  if (ifaces_off && dex_has(x, ifaces_off, 4) && dex_has(x, (uint64_t)ifaces_off + 4, (uint64_t)rd32(x->d + ifaces_off) * 2)) {
    const uint8_t *l = x->d + ifaces_off;
    c->iface_n = (int)rd32(l);
    c->ifaces = (const char **)zalloc(sizeof(char *) * (size_t)c->iface_n);
    for (int i = 0; i < c->iface_n; ++i) c->ifaces[i] = dex_type(x, rd16(l + 4 + i * 2));
  }
  c->kind = c->super ? c->super->kind : K_PLAIN;
  const int base = c->super ? c->super->slots : 0;
  c->slots = base;
  if (!data_off || !dex_has(x, data_off, 1)) return;
  const uint8_t *p = x->d + data_off;
  const uint32_t sn = uleb(&p), in = uleb(&p), dn = uleb(&p), vn = uleb(&p);
  /* each field takes at least 2 bytes and each method 3: more than the file holds means a broken class */
  if (((uint64_t)sn + in) * 2 + ((uint64_t)dn + vn) * 3 > x->n - data_off) return;
  c->sf = (field *)zalloc(sizeof(field) * (sn ? sn : 1));
  c->inf = (field *)zalloc(sizeof(field) * (in ? in : 1));
  c->m = (method *)zalloc(sizeof(method) * ((dn + vn) ? dn + vn : 1));
  uint32_t fidx = 0;
  for (uint32_t i = 0; i < sn; ++i) {
    fidx += uleb(&p);
    uleb(&p);
    if (fidx >= x->field_n) continue;
    const uint8_t *fi = x->d + x->field_off + fidx * 8;
    field *f = &c->sf[c->sf_n++];
    f->owner = c;
    f->is_static = true;
    f->type = dex_type(x, rd16(fi + 2));
    f->name = dex_str(x, rd32(fi + 4));
  }
  fidx = 0;
  for (uint32_t i = 0; i < in; ++i) {
    fidx += uleb(&p);
    uleb(&p);
    if (fidx >= x->field_n) continue;
    const uint8_t *fi = x->d + x->field_off + fidx * 8;
    field *f = &c->inf[c->inf_n++];
    f->owner = c;
    f->type = dex_type(x, rd16(fi + 2));
    f->name = dex_str(x, rd32(fi + 4));
    f->index = c->slots++;
  }
  for (int pass = 0; pass < 2; ++pass) {
    uint32_t midx = 0;
    const uint32_t n = pass == 0 ? dn : vn;
    for (uint32_t i = 0; i < n; ++i) {
      midx += uleb(&p);
      const uint32_t access = uleb(&p), code = uleb(&p);
      if (midx >= x->meth_n) continue;
      const uint8_t *mi = x->d + x->meth_off + midx * 8;
      method *m = &c->m[c->m_n++];
      m->owner = c;
      m->x = x;
      m->access = access;
      m->code = dex_code_ok(x, code) ? x->d + code : NULL;
      m->name = dex_str(x, rd32(mi + 4));
      m->sig = proto_sig(x, rd16(mi + 2));
      m->shorty = proto_shorty(x, rd16(mi + 2));
    }
  }
  /* initial static values */
  if (static_off && dex_has(x, static_off, 1)) {
    const uint8_t *q = x->d + static_off;
    const uint32_t count = uleb(&q);
    for (uint32_t i = 0; i < count && (int)i < c->sf_n && q < x->d + x->n; ++i) {
      const uint8_t h = *q++;
      const int type = h & 0x1f, arg = h >> 5;
      slot v;
      v.j = 0;
      uint64_t raw = 0;
      if (type != 0x1c && type != 0x1d && type != 0x1e && type != 0x1f) {
        const int sz = (type == 0x1e || type == 0x1f) ? 0 : arg + 1;
        for (int b = 0; b < sz; ++b) raw |= (uint64_t)q[b] << (8 * b);
        q += sz;
      }
      switch (type) {
      case 0x00: SETI(v, (int8_t)raw); break;
      case 0x02: SETI(v, (int16_t)raw); break;
      case 0x03: SETI(v, (uint16_t)raw); break;
      case 0x04: {
        int32_t s = (int32_t)(uint32_t)raw;
        if (arg < 3) s = (int32_t)((uint32_t)raw << (8 * (3 - arg))) >> (8 * (3 - arg));
        SETI(v, s);
      } break;
      case 0x06: {
        int64_t s = (int64_t)raw;
        if (arg < 7) s = (int64_t)(raw << (8 * (7 - arg))) >> (8 * (7 - arg));
        v.j = s;
      } break;
      case 0x10: { uint32_t b = (uint32_t)(raw << (8 * (3 - arg))); v.j = 0; memcpy(&v.f, &b, 4); } break;
      case 0x11: { uint64_t b = raw << (8 * (7 - arg)); memcpy(&v.d, &b, 8); } break;
      case 0x17: {
        extern obj *str_intern(dex * x, uint32_t idx);
        v.l = str_intern(x, (uint32_t)raw);
      } break;
      case 0x1e: v.j = 0; break;
      case 0x1f: SETI(v, arg); break;
      default: v.j = 0; break; /* types, enums, arrays: not used for primitives here */
      }
      c->sf[i].value = v;
    }
  }
}

static cls *find_class(const char *desc) {
  cls *c = tab_get(desc);
  if (c) return c;
  c = (cls *)zalloc(sizeof(cls));
  c->desc = desc;
  int dexi;
  uint32_t def;
  if (desc[0] == 'L' && idx_find(desc, &dexi, &def)) {
    c->x = &V->dexes[dexi];
    c->def = def;
    tab_put(c);
    parse_class(c);
    return c;
  }
  /* library (or array) class */
  c->native = true;
  c->state = 2;
  c->kind = desc[0] == '[' ? K_ARRAY : K_PLAIN;
  if (desc[0] != '[') c->slots = 8; /* room for public fields (RectF.left, PointF.x, ...) */
  tab_put(c);
  for (size_t i = 0; i < sizeof(kLib) / sizeof(kLib[0]); ++i) {
    if (strcmp(kLib[i].desc, desc) == 0) {
      c->kind = kLib[i].kind;
      if (kLib[i].super) c->super = find_class(kLib[i].super);
      return c;
    }
  }
  if (strcmp(desc, "Ljava/lang/Object;") != 0) c->super = find_class("Ljava/lang/Object;");
  return c;
}

static obj *new_obj(cls *c) {
  obj *o = (obj *)zalloc(sizeof(obj));
  o->c = c;
  o->kind = c->kind;
  if (c->slots) o->f = (slot *)zalloc(sizeof(slot) * (size_t)c->slots);
  return o;
}

/* The two ByteOrder constants, shared so identity comparisons work. */
static obj *byte_order(bool little) {
  static obj *orders[2];
  static vm *owner;
  if (owner != V) orders[0] = orders[1] = NULL, owner = V;
  if (!orders[little]) {
    orders[little] = new_obj(find_class("Ljava/nio/ByteOrder;"));
    orders[little]->p.box.t = little ? 'L' : 'B';
  }
  return orders[little];
}

static size_t elem_size(char e) {
  switch (e) {
  case 'Z': case 'B': return 1;
  case 'C': case 'S': return 2;
  case 'I': case 'F': return 4;
  case 'J': case 'D': return 8;
  default: return sizeof(obj *);
  }
}

static obj *new_array(const char *desc, int32_t len) {
  obj *o = new_obj(find_class(desc));
  o->kind = K_ARRAY;
  o->elem = desc[1];
  o->len = len;
  if (len > 0 && elem_size(o->elem) * (size_t)len > BR_ARRAY_CAP) {
    /* refused: an empty array, and the running code is stopped at its next instruction */
    o->len = 0;
    len = 0;
    if (V) V->budget = 0;
  }
  o->data = zalloc(elem_size(o->elem) * (size_t)(len > 0 ? len : 1));
  return o;
}

/* ---- strings ------------------------------------------------------------------------------- */

static obj *new_string16(const uint16_t *s, int32_t n) {
  obj *o = new_obj(find_class("Ljava/lang/String;"));
  o->p.str.s = (uint16_t *)zalloc(sizeof(uint16_t) * (size_t)(n + 1));
  if (n) memcpy(o->p.str.s, s, sizeof(uint16_t) * (size_t)n);
  o->p.str.n = n;
  return o;
}

static obj *new_string_mutf8(const char *m) {
  const size_t len = strlen(m);
  uint16_t *tmp = (uint16_t *)zalloc(sizeof(uint16_t) * (len + 1));
  int32_t n = 0;
  const uint8_t *p = (const uint8_t *)m;
  while (*p) {
    uint8_t a = *p++;
    if (a < 0x80) tmp[n++] = a;
    else if ((a & 0xe0) == 0xc0 && p[0]) {
      tmp[n++] = (uint16_t)(((a & 0x1f) << 6) | (*p++ & 0x3f));
    } else if ((a & 0xf0) == 0xe0 && p[0] && p[1]) {
      const uint8_t b = *p++, c = *p++;
      tmp[n++] = (uint16_t)(((a & 0x0f) << 12) | ((b & 0x3f) << 6) | (c & 0x3f));
    } else if ((a & 0xf8) == 0xf0 && p[0] && p[1] && p[2]) {
      /* 4-byte UTF-8 (resource strings, e.g. an emoji in a mod's bike name): a surrogate pair */
      const uint32_t cp = ((uint32_t)(a & 0x07) << 18) | ((uint32_t)(p[0] & 0x3f) << 12) | ((uint32_t)(p[1] & 0x3f) << 6) | (p[2] & 0x3f);
      p += 3;
      tmp[n++] = (uint16_t)(0xd800 + ((cp - 0x10000) >> 10));
      tmp[n++] = (uint16_t)(0xdc00 + ((cp - 0x10000) & 0x3ff));
    } else {
      tmp[n++] = '?'; /* malformed or cut short */
    }
  }
  obj *o = new_string16(tmp, n);
  free(tmp);
  return o;
}

static obj *new_string_c(const char *s) { return new_string_mutf8(s); }

obj *str_intern(dex *x, uint32_t idx) {
  if (idx >= x->str_n) return NULL;
  if (!x->strings[idx]) x->strings[idx] = new_string_mutf8(dex_str(x, idx));
  return x->strings[idx];
}

/* ASCII copy for comparisons and messages. */
static void str_ascii(const obj *s, char *out, size_t size) {
  size_t i = 0;
  if (s && s->kind == K_STRING)
    for (; i + 1 < size && (int32_t)i < s->p.str.n; ++i) out[i] = (char)(s->p.str.s[i] < 128 ? s->p.str.s[i] : '?');
  if (size) out[i] = 0;
}

static bool str_eq(const obj *a, const obj *b) {
  if (a == b) return true;
  if (!a || !b || a->kind != K_STRING || b->kind != K_STRING || a->p.str.n != b->p.str.n) return false;
  return memcmp(a->p.str.s, b->p.str.s, sizeof(uint16_t) * (size_t)a->p.str.n) == 0;
}

static void sb_append16(obj *sb, const uint16_t *s, int32_t n) {
  int32_t need = sb->p.str.n + n + 1;
  sb->p.str.s = (uint16_t *)realloc(sb->p.str.s, sizeof(uint16_t) * (size_t)need);
  memcpy(sb->p.str.s + sb->p.str.n, s, sizeof(uint16_t) * (size_t)n);
  sb->p.str.n += n;
}

static void sb_append_c(obj *sb, const char *s) {
  uint16_t tmp[96];
  int32_t n = 0;
  while (*s && n < 96) tmp[n++] = (uint8_t)*s++;
  sb_append16(sb, tmp, n);
}

/* ---- exceptions ------------------------------------------------------------------------------ */

static void throw_new(const char *desc, const char *msg) {
  obj *e = new_obj(find_class(desc));
  e->kind = K_THROWABLE;
  e->p.thr.msg = msg ? new_string_c(msg) : NULL;
  V->exc = e;
}

static bool is_subclass(cls *c, const char *desc) {
  for (; c; c = c->super) {
    if (strcmp(c->desc, desc) == 0) return true;
    for (int i = 0; i < c->iface_n; ++i) {
      if (strcmp(c->ifaces[i], desc) == 0) return true;
      cls *ic = find_class(c->ifaces[i]);
      if (ic != c && !ic->native && is_subclass(ic, desc)) return true;
    }
    if (c->native) {
      if (c->kind == K_LIST)
        for (size_t i = 0; i < sizeof(kListIfaces) / sizeof(kListIfaces[0]); ++i)
          if (strcmp(kListIfaces[i], desc) == 0) return true;
      if (c->kind == K_MAP)
        for (size_t i = 0; i < sizeof(kMapIfaces) / sizeof(kMapIfaces[0]); ++i)
          if (strcmp(kMapIfaces[i], desc) == 0) return true;
    }
  }
  return false;
}

static bool instance_of(obj *o, const char *desc) {
  if (!o) return false;
  if (strcmp(desc, "Ljava/lang/Object;") == 0) return true;
  if (o->kind == K_ARRAY) return desc[0] == '[' && (strcmp(o->c->desc, desc) == 0 || o->elem == 'L');
  return is_subclass(o->c, desc);
}

/* ============================================================================================
 * vm: method lookup and invocation
 * ============================================================================================ */

static int run(method *m, slot *args, int nargs, slot *ret);
static int call_native(cls *runtime, const char *decl, const char *name, const char *sig, slot *args, int nargs, slot *ret, bool is_static);

/* The Context the bike scan hands to the game's name methods, and its string lookup (the APK's
 * resource table, see arsc below). */
static obj *g_res_context;
static bool res_string(uint32_t id, char *out, size_t size);

static method *class_method(cls *c, const char *name, const char *sig) {
  for (int i = 0; i < c->m_n; ++i)
    if (strcmp(c->m[i].name, name) == 0 && strcmp(c->m[i].sig, sig) == 0) return &c->m[i];
  return NULL;
}

/* Walks the class and its supers (and interfaces, for default methods). */
static method *find_method(cls *c, const char *name, const char *sig) {
  for (cls *k = c; k; k = k->super) {
    method *m = class_method(k, name, sig);
    if (m && (m->code || !(m->access & 0x400))) return m;
  }
  for (cls *k = c; k; k = k->super)
    for (int i = 0; i < k->iface_n; ++i) {
      cls *ic = find_class(k->ifaces[i]);
      if (ic->native) continue;
      method *m = find_method(ic, name, sig);
      if (m && m->code) return m;
    }
  return NULL;
}

static int init_class(cls *c) {
  if (c->state) return 0;
  c->state = 1;
  if (c->super && init_class(c->super)) return 1;
  method *clinit = class_method(c, "<clinit>", "()V");
  slot r;
  if (clinit && clinit->code && run(clinit, NULL, 0, &r)) return 1;
  c->state = 2;
  return 0;
}

static const char *meth_sig(dex *x, uint32_t midx) {
  if (midx >= x->meth_n) return "()V";
  if (!x->meth_sig[midx]) x->meth_sig[midx] = proto_sig(x, rd16(x->d + x->meth_off + midx * 8 + 2));
  return x->meth_sig[midx];
}

static field *resolve_field(dex *x, uint32_t fidx, bool want_static) {
  if (fidx >= x->field_n) return NULL;
  if (x->fields[fidx]) return x->fields[fidx];
  const uint8_t *fi = x->d + x->field_off + fidx * 8;
  const char *cdesc = dex_type(x, rd16(fi));
  const char *name = dex_str(x, rd32(fi + 4));
  cls *declared = find_class(cdesc);
  if (declared->native && want_static) {
    /* a library constant: ByteOrder's two orders; anything else reads as zero / null */
    field *f = (field *)zalloc(sizeof(field));
    f->owner = declared;
    f->name = name;
    f->type = dex_type(x, rd16(fi + 2));
    f->is_static = true;
    if (strcmp(cdesc, "Ljava/nio/ByteOrder;") == 0) f->value.l = byte_order(strcmp(name, "LITTLE_ENDIAN") == 0);
    return x->fields[fidx] = f;
  }
  if (declared->native && !want_static) {
    /* a library class's public field: numbered as first used */
    for (int i = 0; i < declared->inf_n; ++i)
      if (strcmp(declared->inf[i].name, name) == 0) return x->fields[fidx] = &declared->inf[i];
    if (declared->inf_n >= 8) {
      set_err("too many fields on %s", cdesc);
      return NULL;
    }
    if (!declared->inf) declared->inf = (field *)zalloc(sizeof(field) * 8);
    field *f = &declared->inf[declared->inf_n];
    f->owner = declared;
    f->name = name;
    f->type = dex_type(x, rd16(fi + 2));
    f->index = declared->inf_n++;
    return x->fields[fidx] = f;
  }
  for (cls *c = declared; c; c = c->super) {
    field *list = want_static ? c->sf : c->inf;
    const int n = want_static ? c->sf_n : c->inf_n;
    for (int i = 0; i < n; ++i)
      if (strcmp(list[i].name, name) == 0) return x->fields[fidx] = &list[i];
    /* a static field can also come from an implemented interface */
    if (want_static)
      for (int k = 0; k < c->iface_n; ++k) {
        cls *ic = find_class(c->ifaces[k]);
        for (int i = 0; i < ic->sf_n; ++i)
          if (strcmp(ic->sf[i].name, name) == 0) return x->fields[fidx] = &ic->sf[i];
      }
  }
  set_err("missing field %s.%s", cdesc, name);
  return NULL;
}

enum { INV_VIRTUAL, INV_SUPER, INV_DIRECT, INV_STATIC, INV_INTERFACE };

static int neutral(const char *sig, slot *args, int nargs, bool is_static, slot *ret);

/* The game's online services, which a level never needs but some level code asks: their calls
 * answer as the game does when the service has no value (its built-in defaults). Their names are
 * not obfuscated. */
static const char *const kServices[] = {
    "Lcom/topfreegames/bikerace/AppRemoteConfig;",
};

static bool is_service(const char *desc) {
  for (size_t i = 0; i < sizeof(kServices) / sizeof(kServices[0]); ++i)
    if (strcmp(kServices[i], desc) == 0) return true;
  return false;
}

static int service_call(const char *desc, const char *name, const char *sig, slot *args, int nargs, bool is_static, slot *ret) {
  ret->j = 0;
  const char *r = strrchr(sig, ')');
  /* the singleton getter: a stand-in instance, so calls on it reach here too */
  if (r && strcmp(r + 1, desc) == 0) {
    ret->l = new_obj(find_class(desc));
    return 0;
  }
  (void)name;
  return neutral(sig, args, nargs, is_static, ret);
}

static int invoke(method *caller, int kind, uint32_t midx, slot *args, int nargs, slot *ret) {
  dex *x = caller->x;
  if (midx >= x->meth_n) {
    set_err("bad method index %u in %s.%s", midx, caller->owner->desc, caller->name);
    return 1;
  }
  const uint8_t *mi = x->d + x->meth_off + midx * 8;
  const char *cdesc = dex_type(x, rd16(mi));
  const char *name = dex_str(x, rd32(mi + 4));
  const char *sig = meth_sig(x, midx);
  ret->j = 0;
  if (is_service(cdesc)) return service_call(cdesc, name, sig, args, nargs, kind == INV_STATIC, ret);
  if (kind == INV_STATIC) {
    cls *c = find_class(cdesc);
    if (!c->native) {
      if (init_class(c)) return 1;
      method *m = find_method(c, name, sig);
      if (m && m->code) return run(m, args, nargs, ret);
    }
    return call_native(c, cdesc, name, sig, args, nargs, ret, true);
  }
  obj *self = args[0].l;
  if (!self && (strncmp(cdesc, "Landroid/", 9) == 0 || strncmp(cdesc, "Lcom/google/", 12) == 0)) {
    /* the platform object a blank service would have held (preferences, context): its default */
    return neutral(sig, args, nargs, false, ret);
  }
  if (!self) {
    char msg[200];
    snprintf(msg, sizeof msg, "%s.%s on null", cdesc, name);
    throw_new("Ljava/lang/NullPointerException;", msg);
    return 1;
  }
  cls *start;
  if (kind == INV_SUPER) start = caller->owner->super;
  else if (kind == INV_DIRECT) start = find_class(cdesc);
  else start = self->c;
  if (start && !start->native) {
    method *m = find_method(start, name, sig);
    if (m && m->code) return run(m, args, nargs, ret);
  }
  /* library code: from the runtime class's nearest library ancestor */
  cls *lib = start;
  while (lib && !lib->native) lib = lib->super;
  return call_native(lib ? lib : find_class("Ljava/lang/Object;"), cdesc, name, sig, args, nargs, ret, false);
}

/* ============================================================================================
 * vm: library (natives)
 * ============================================================================================ */

static obj *box(const char *desc, char t, slot v) {
  obj *o = new_obj(find_class(desc));
  o->kind = K_BOX;
  o->p.box.t = t;
  o->p.box.v = v;
  return o;
}

static bool val_eq(obj *a, obj *b) {
  if (a == b) return true;
  if (!a || !b) return false;
  if (a->kind == K_STRING && b->kind == K_STRING) return str_eq(a, b);
  if (a->kind == K_BOX && b->kind == K_BOX) return a->p.box.t == b->p.box.t && a->p.box.v.j == b->p.box.v.j;
  return false;
}

static int32_t str_hash(const obj *s) {
  int32_t h = 0;
  for (int32_t i = 0; i < s->p.str.n; ++i) h = (int32_t)(31u * (uint32_t)h + s->p.str.s[i]);
  return h;
}

static void list_add(obj *l, int32_t at, obj *v) {
  if (l->p.list.n + 1 > l->p.list.cap) {
    l->p.list.cap = l->p.list.cap ? l->p.list.cap * 2 : 8;
    l->p.list.v = (obj **)realloc(l->p.list.v, sizeof(obj *) * (size_t)l->p.list.cap);
  }
  if (at < 0 || at > l->p.list.n) at = l->p.list.n;
  memmove(l->p.list.v + at + 1, l->p.list.v + at, sizeof(obj *) * (size_t)(l->p.list.n - at));
  l->p.list.v[at] = v;
  l->p.list.n++;
}

static int map_find(obj *m, obj *k) {
  for (int32_t i = 0; i < m->p.map.n; ++i)
    if (val_eq(m->p.map.k[i], k)) return i;
  return -1;
}

static void map_put(obj *m, obj *k, obj *v, obj **old) {
  const int i = map_find(m, k);
  if (i >= 0) {
    if (old) *old = m->p.map.v[i];
    m->p.map.v[i] = v;
    return;
  }
  if (old) *old = NULL;
  if (m->p.map.n + 1 > m->p.map.cap) {
    m->p.map.cap = m->p.map.cap ? m->p.map.cap * 2 : 8;
    m->p.map.k = (obj **)realloc(m->p.map.k, sizeof(obj *) * (size_t)m->p.map.cap);
    m->p.map.v = (obj **)realloc(m->p.map.v, sizeof(obj *) * (size_t)m->p.map.cap);
  }
  m->p.map.k[m->p.map.n] = k;
  m->p.map.v[m->p.map.n] = v;
  m->p.map.n++;
}

static int32_t f2i(float f) {
  if (f != f) return 0;
  if (f >= 2147483648.0f) return INT32_MAX;
  if (f <= -2147483648.0f) return INT32_MIN;
  return (int32_t)f;
}
static int64_t f2l(double f) {
  if (f != f) return 0;
  if (f >= 9223372036854775808.0) return INT64_MAX;
  if (f <= -9223372036854775808.0) return INT64_MIN;
  return (int64_t)f;
}
static int32_t d2i(double f) {
  if (f != f) return 0;
  if (f >= 2147483648.0) return INT32_MAX;
  if (f <= -2147483648.0) return INT32_MIN;
  return (int32_t)f;
}

static void fmt_float(char *out, size_t n, double v) {
  /* Java's Float/Double toString shape is only used for log text here. */
  snprintf(out, n, "%g", v);
}

/* The neutral answer for a call that leaves the level code (platform services). */
static int neutral(const char *sig, slot *args, int nargs, bool is_static, slot *ret) {
  const char *r = strrchr(sig, ')');
  ret->j = 0;
  if (!r) return 0;
  ++r;
  /* a "get(key, default)" style call answers its default */
  const char *p = sig + 1;
  int ai = is_static ? 0 : 1;
  int last_bool = -1, last_int = -1, last_float = -1;
  while (*p && *p != ')') {
    if (*p == 'Z') last_bool = ai;
    if (*p == 'I' || *p == 'J') last_int = ai;
    if (*p == 'F' || *p == 'D') last_float = ai;
    if (*p == 'J' || *p == 'D') ai++;
    if (*p == 'L') { while (*p != ';') ++p; }
    else if (*p == '[') { while (*p == '[') ++p; if (*p == 'L') while (*p != ';') ++p; }
    ++p;
    ++ai;
  }
  if (*r == 'Z' && last_bool >= 0 && last_bool < nargs) SETI(*ret, args[last_bool].i);
  else if ((*r == 'I' || *r == 'J') && last_int >= 0 && last_int < nargs) *ret = args[last_int];
  else if ((*r == 'F' || *r == 'D') && last_float >= 0 && last_float < nargs) *ret = args[last_float];
  return 0;
}

/* A library object's public field by name, numbered on first use (shared with bytecode access). */
static slot *lib_field(obj *o, const char *name) {
  static slot dummy;
  cls *c = o->c;
  while (c && !c->native) c = c->super;
  if (!c || !o->f) {
    dummy.j = 0;
    return &dummy;
  }
  for (int i = 0; i < c->inf_n; ++i)
    if (strcmp(c->inf[i].name, name) == 0) return &o->f[c->inf[i].index];
  if (c->inf_n >= 8) {
    dummy.j = 0;
    return &dummy;
  }
  if (!c->inf) c->inf = (field *)zalloc(sizeof(field) * 8);
  field *f = &c->inf[c->inf_n];
  f->owner = c;
  f->name = name;
  f->type = "F";
  f->index = c->inf_n++;
  return &o->f[f->index];
}

static bool sig_is(const char *name, const char *sig, const char *n2, const char *s2) { return strcmp(name, n2) == 0 && strcmp(sig, s2) == 0; }

/* a > b in Java's Float.compare order. */
static bool float_after(float a, float b) {
  if (a != a) return b == b;
  if (b != b) return false;
  if (a == b) return signbit(b) && !signbit(a);
  return a > b;
}

static int call_native(cls *rt, const char *decl, const char *name, const char *sig, slot *args, int nargs, slot *ret, bool is_static) {
  ret->j = 0;
  obj *self = is_static ? NULL : args[0].l;
  const int k = self ? self->kind : -1;
#define IS(n, s) sig_is(name, sig, n, s)
#define A(i) args[(i)]
  /* ---- the bike scan's Context: strings from the APK's own resource table ---- */
  if (self && self == g_res_context) {
    if (IS("getString", "(I)Ljava/lang/String;") || IS("getText", "(I)Ljava/lang/CharSequence;")) {
      char text[256];
      ret->l = res_string(A(1).u, text, sizeof text) ? new_string_c(text) : new_string_c("");
      return 0;
    }
    if (strcmp(sig, "()Landroid/content/res/Resources;") == 0 || strcmp(sig, "()Landroid/content/Context;") == 0) {
      ret->l = self; /* getResources(), getApplicationContext(): the same strings */
      return 0;
    }
  }
  /* ---- Object ---- */
  if (!is_static) {
    if (strcmp(name, "<init>") == 0 && (k == K_PLAIN || k == K_ENUM) && strcmp(sig, "()V") == 0) return 0;
    if (IS("getClass", "()Ljava/lang/Class;")) { ret->l = self; return 0; }
    if (IS("hashCode", "()I") && k != K_STRING && k != K_BOX) { SETI(*ret, (int32_t)(intptr_t)self); return 0; }
    if (IS("equals", "(Ljava/lang/Object;)Z") && k != K_STRING && k != K_BOX) { SETI(*ret, self == A(1).l); return 0; }
    if (IS("clone", "()Ljava/lang/Object;") && k == K_ARRAY) {
      obj *c = new_array(self->c->desc, self->len);
      memcpy(c->data, self->data, elem_size(self->elem) * (size_t)self->len);
      ret->l = c;
      return 0;
    }
  }
  /* ---- arrays / System ---- */
  if (strcmp(decl, "Ljava/lang/System;") == 0) {
    if (IS("arraycopy", "(Ljava/lang/Object;ILjava/lang/Object;II)V")) {
      obj *src = A(0).l, *dst = A(2).l;
      if (!src || !dst) { throw_new("Ljava/lang/NullPointerException;", "arraycopy"); return 1; }
      const size_t es = elem_size(src->elem);
      memmove((uint8_t *)dst->data + es * (size_t)A(3).i, (uint8_t *)src->data + es * (size_t)A(1).i, es * (size_t)A(4).i);
      return 0;
    }
    if (IS("currentTimeMillis", "()J") || IS("nanoTime", "()J")) { ret->j = 0; return 0; }
    return neutral(sig, args, nargs, is_static, ret);
  }
  if (strcmp(decl, "Ljava/util/Collections;") == 0 && strncmp(name, "unmodifiable", 12) == 0 && nargs == 1) {
    ret->l = A(0).l; /* a read-only view: the collection itself */
    return 0;
  }
  if (strcmp(decl, "Ljava/util/Arrays;") == 0) {
    if (strcmp(name, "fill") == 0 && nargs >= 2) {
      obj *a = A(0).l;
      if (!a) return 0;
      const size_t es = elem_size(a->elem);
      int32_t from = 0, to = a->len;
      const slot v = nargs >= 4 ? A(3) : A(1);
      if (nargs >= 4) { from = A(1).i; to = A(2).i; }
      for (int32_t i = from; i < to; ++i) memcpy((uint8_t *)a->data + es * (size_t)i, &v, es);
      return 0;
    }
    if (strcmp(name, "copyOf") == 0) {
      obj *a = A(0).l;
      obj *c = new_array(a->c->desc, A(1).i);
      const int32_t n = a->len < A(1).i ? a->len : A(1).i;
      memcpy(c->data, a->data, elem_size(a->elem) * (size_t)n);
      ret->l = c;
      return 0;
    }
    if (IS("sort", "([FII)V") || IS("sort", "([F)V")) {
      obj *a = A(0).l;
      if (!a) return 0;
      const int32_t from = nargs >= 3 ? A(1).i : 0, to = nargs >= 3 ? A(2).i : a->len;
      float *v = (float *)a->data;
      /* Java's float order: -0.0 before 0.0, NaN last; insertion sort keeps it simple and exact. */
      for (int32_t i = from + 1; i < to; ++i) {
        const float x = v[i];
        int32_t j = i - 1;
        while (j >= from && float_after(v[j], x)) { v[j + 1] = v[j]; --j; }
        v[j + 1] = x;
      }
      return 0;
    }
    if (IS("asList", "([Ljava/lang/Object;)Ljava/util/List;")) {
      obj *l = new_obj(find_class("Ljava/util/ArrayList;"));
      obj *a = A(0).l;
      for (int32_t i = 0; a && i < a->len; ++i) list_add(l, -1, ((obj **)a->data)[i]);
      ret->l = l;
      return 0;
    }
  }
  /* ---- Math ---- */
  if (strcmp(decl, "Ljava/lang/Math;") == 0 || strcmp(decl, "Ljava/lang/StrictMath;") == 0) {
    if (IS("sin", "(D)D")) { ret->d = sin(A(0).d); return 0; }
    if (IS("cos", "(D)D")) { ret->d = cos(A(0).d); return 0; }
    if (IS("tan", "(D)D")) { ret->d = tan(A(0).d); return 0; }
    if (IS("atan", "(D)D")) { ret->d = atan(A(0).d); return 0; }
    if (IS("atan2", "(DD)D")) { ret->d = atan2(A(0).d, A(2).d); return 0; }
    if (IS("asin", "(D)D")) { ret->d = asin(A(0).d); return 0; }
    if (IS("acos", "(D)D")) { ret->d = acos(A(0).d); return 0; }
    if (IS("sqrt", "(D)D")) { ret->d = sqrt(A(0).d); return 0; }
    if (IS("pow", "(DD)D")) { ret->d = pow(A(0).d, A(2).d); return 0; }
    if (IS("exp", "(D)D")) { ret->d = exp(A(0).d); return 0; }
    if (IS("log", "(D)D")) { ret->d = log(A(0).d); return 0; }
    if (IS("floor", "(D)D")) { ret->d = floor(A(0).d); return 0; }
    if (IS("ceil", "(D)D")) { ret->d = ceil(A(0).d); return 0; }
    if (IS("toRadians", "(D)D")) { ret->d = A(0).d / 180.0 * 3.141592653589793; return 0; }
    if (IS("toDegrees", "(D)D")) { ret->d = A(0).d * 180.0 / 3.141592653589793; return 0; }
    if (IS("abs", "(F)F")) { SETF(*ret, fabsf(A(0).f)); return 0; }
    if (IS("abs", "(D)D")) { ret->d = fabs(A(0).d); return 0; }
    if (IS("abs", "(I)I")) { SETI(*ret, A(0).i < 0 ? (int32_t)(0u - A(0).u) : A(0).i); return 0; }
    if (IS("max", "(FF)F")) { const float a = A(0).f, b = A(1).f; SETF(*ret, (a != a || b != b) ? NAN : (a > b ? a : b)); return 0; }
    if (IS("min", "(FF)F")) { const float a = A(0).f, b = A(1).f; SETF(*ret, (a != a || b != b) ? NAN : (a < b ? a : b)); return 0; }
    if (IS("max", "(II)I")) { SETI(*ret, A(0).i > A(1).i ? A(0).i : A(1).i); return 0; }
    if (IS("min", "(II)I")) { SETI(*ret, A(0).i < A(1).i ? A(0).i : A(1).i); return 0; }
    if (IS("max", "(DD)D")) { ret->d = A(0).d > A(2).d ? A(0).d : A(2).d; return 0; }
    if (IS("min", "(DD)D")) { ret->d = A(0).d < A(2).d ? A(0).d : A(2).d; return 0; }
    if (IS("round", "(F)I")) { const float f = A(0).f; SETI(*ret, f != f ? 0 : f2i(floorf(f + 0.5f))); return 0; }
    if (IS("round", "(D)J")) { ret->j = f2l(floor(A(0).d + 0.5)); return 0; }
    if (IS("signum", "(F)F")) { const float f = A(0).f; SETF(*ret, f > 0 ? 1.f : f < 0 ? -1.f : f); return 0; }
  }
  /* ---- boxes and parsing ---- */
  if (strcmp(decl, "Ljava/lang/Float;") == 0) {
    if (IS("valueOf", "(F)Ljava/lang/Float;")) { ret->l = box(decl, 'F', A(0)); return 0; }
    if (IS("floatToIntBits", "(F)I") || IS("floatToRawIntBits", "(F)I")) { SETI(*ret, A(0).i); return 0; }
    if (IS("intBitsToFloat", "(I)F")) { SETI(*ret, A(0).i); return 0; }
    if (IS("isNaN", "(F)Z")) { SETI(*ret, A(0).f != A(0).f); return 0; }
    if (IS("compare", "(FF)I")) { const float a = A(0).f, b = A(1).f; SETI(*ret, a < b ? -1 : a > b ? 1 : 0); return 0; }
    if (IS("parseFloat", "(Ljava/lang/String;)F")) { char b[64]; str_ascii(A(0).l, b, sizeof b); SETF(*ret, strtof(b, NULL)); return 0; }
  }
  if (strcmp(decl, "Ljava/lang/Double;") == 0) {
    if (IS("valueOf", "(D)Ljava/lang/Double;")) { ret->l = box(decl, 'D', A(0)); return 0; }
    if (IS("doubleToLongBits", "(D)J") || IS("doubleToRawLongBits", "(D)J") || IS("longBitsToDouble", "(J)D")) { *ret = A(0); return 0; }
    if (IS("parseDouble", "(Ljava/lang/String;)D")) { char b[64]; str_ascii(A(0).l, b, sizeof b); ret->d = strtod(b, NULL); return 0; }
  }
  if (strcmp(decl, "Ljava/lang/Integer;") == 0) {
    if (IS("valueOf", "(I)Ljava/lang/Integer;")) { ret->l = box(decl, 'I', A(0)); return 0; }
    if (IS("parseInt", "(Ljava/lang/String;)I") || IS("parseInt", "(Ljava/lang/String;I)I") || IS("valueOf", "(Ljava/lang/String;)Ljava/lang/Integer;")) {
      char b[64];
      str_ascii(A(0).l, b, sizeof b);
      const int radix = nargs > 1 && strstr(sig, ";I)") ? A(1).i : 10;
      char *end;
      const long v = strtol(b, &end, radix);
      if (!b[0] || *end) { throw_new("Ljava/lang/NumberFormatException;", b); return 1; }
      if (sig[strlen(sig) - 1] == ';') ret->l = box(decl, 'I', (slot){.j = (int64_t)(uint32_t)v});
      else SETI(*ret, (int32_t)v);
      return 0;
    }
    if (IS("toString", "(I)Ljava/lang/String;")) { char b[24]; snprintf(b, sizeof b, "%d", A(0).i); ret->l = new_string_c(b); return 0; }
  }
  if (strcmp(decl, "Ljava/lang/Long;") == 0) {
    if (IS("valueOf", "(J)Ljava/lang/Long;")) { ret->l = box(decl, 'J', A(0)); return 0; }
    if (IS("parseLong", "(Ljava/lang/String;)J") || IS("parseLong", "(Ljava/lang/String;I)J")) {
      char b[64];
      str_ascii(A(0).l, b, sizeof b);
      ret->j = strtoll(b, NULL, nargs > 1 ? A(1).i : 10);
      return 0;
    }
  }
  if (strcmp(decl, "Ljava/lang/Boolean;") == 0) {
    if (IS("valueOf", "(Z)Ljava/lang/Boolean;")) { ret->l = box(decl, 'Z', A(0)); return 0; }
    if (IS("parseBoolean", "(Ljava/lang/String;)Z") || IS("valueOf", "(Ljava/lang/String;)Ljava/lang/Boolean;")) {
      char b[16];
      str_ascii(A(0).l, b, sizeof b);
      int t = 1;
      const char *w = "true";
      for (int i = 0; i < 5; ++i) {
        char c = b[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c != w[i]) { t = 0; break; }
      }
      if (sig[strlen(sig) - 1] == ';') ret->l = box(decl, 'Z', (slot){.j = t});
      else SETI(*ret, t);
      return 0;
    }
  }
  if (strcmp(decl, "Ljava/lang/Short;") == 0 && IS("valueOf", "(S)Ljava/lang/Short;")) { ret->l = box(decl, 'S', A(0)); return 0; }
  if (strcmp(decl, "Ljava/lang/Byte;") == 0 && IS("valueOf", "(B)Ljava/lang/Byte;")) { ret->l = box(decl, 'B', A(0)); return 0; }
  if (strcmp(decl, "Ljava/lang/Character;") == 0) {
    if (IS("valueOf", "(C)Ljava/lang/Character;")) { ret->l = box(decl, 'C', A(0)); return 0; }
    if (IS("digit", "(CI)I")) {
      const int c = A(0).i & 0xffff, radix = A(1).i;
      int d = -1;
      if (c >= '0' && c <= '9') d = c - '0';
      else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
      else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
      SETI(*ret, d >= 0 && d < radix ? d : -1);
      return 0;
    }
    if (IS("isDigit", "(C)Z")) { const int c = A(0).i & 0xffff; SETI(*ret, c >= '0' && c <= '9'); return 0; }
  }
  if (k == K_BOX) {
    const slot v = self->p.box.v;
    const char t = self->p.box.t;
    double dv = t == 'F' ? v.f : t == 'D' ? v.d : t == 'J' ? (double)v.j : (double)v.i;
    if (IS("floatValue", "()F")) { SETF(*ret, t == 'F' ? v.f : (float)dv); return 0; }
    if (IS("doubleValue", "()D")) { ret->d = dv; return 0; }
    if (IS("intValue", "()I")) { SETI(*ret, t == 'F' ? f2i(v.f) : t == 'D' ? d2i(v.d) : t == 'J' ? (int32_t)v.j : v.i); return 0; }
    if (IS("longValue", "()J")) { ret->j = t == 'J' ? v.j : t == 'F' || t == 'D' ? f2l(dv) : v.i; return 0; }
    if (IS("booleanValue", "()Z") || IS("charValue", "()C") || IS("shortValue", "()S") || IS("byteValue", "()B")) { SETI(*ret, v.i); return 0; }
    if (IS("equals", "(Ljava/lang/Object;)Z")) { SETI(*ret, val_eq(self, A(1).l)); return 0; }
    if (IS("hashCode", "()I")) { SETI(*ret, v.i); return 0; }
    if (IS("toString", "()Ljava/lang/String;")) { char b[48]; if (t == 'F' || t == 'D') fmt_float(b, sizeof b, dv); else snprintf(b, sizeof b, "%lld", (long long)(t == 'J' ? v.j : v.i)); ret->l = new_string_c(b); return 0; }
  }
  /* ---- String ---- */
  if (k == K_STRING) {
    if (IS("length", "()I")) { SETI(*ret, self->p.str.n); return 0; }
    if (IS("charAt", "(I)C")) {
      if (A(1).i < 0 || A(1).i >= self->p.str.n) { throw_new("Ljava/lang/IndexOutOfBoundsException;", "charAt"); return 1; }
      SETI(*ret, self->p.str.s[A(1).i]);
      return 0;
    }
    if (IS("equals", "(Ljava/lang/Object;)Z")) { SETI(*ret, str_eq(self, A(1).l)); return 0; }
    if (IS("hashCode", "()I")) { SETI(*ret, str_hash(self)); return 0; }
    if (IS("isEmpty", "()Z")) { SETI(*ret, self->p.str.n == 0); return 0; }
    if (IS("toString", "()Ljava/lang/String;") || IS("intern", "()Ljava/lang/String;") || IS("trim", "()Ljava/lang/String;")) { ret->l = self; return 0; }
    if (IS("substring", "(I)Ljava/lang/String;") || IS("substring", "(II)Ljava/lang/String;")) {
      const int32_t a = A(1).i, b = nargs > 2 ? A(2).i : self->p.str.n;
      if (a < 0 || b > self->p.str.n || a > b) { throw_new("Ljava/lang/IndexOutOfBoundsException;", "substring"); return 1; }
      ret->l = new_string16(self->p.str.s + a, b - a);
      return 0;
    }
    if (IS("toCharArray", "()[C")) {
      obj *a = new_array("[C", self->p.str.n);
      memcpy(a->data, self->p.str.s, sizeof(uint16_t) * (size_t)self->p.str.n);
      ret->l = a;
      return 0;
    }
    if (IS("concat", "(Ljava/lang/String;)Ljava/lang/String;")) {
      obj *sb = new_obj(find_class("Ljava/lang/StringBuilder;"));
      sb_append16(sb, self->p.str.s, self->p.str.n);
      if (A(1).l) sb_append16(sb, A(1).l->p.str.s, A(1).l->p.str.n);
      ret->l = new_string16(sb->p.str.s, sb->p.str.n);
      return 0;
    }
  }
  if (strcmp(decl, "Ljava/lang/String;") == 0 && is_static && (IS("valueOf", "(Ljava/lang/Object;)Ljava/lang/String;") || strcmp(name, "valueOf") == 0)) {
    ret->l = new_string_c("?");
    return 0;
  }
  /* ---- StringBuilder ---- */
  if (k == K_SB) {
    if (strcmp(name, "<init>") == 0) {
      if (strcmp(sig, "(Ljava/lang/String;)V") == 0 && A(1).l) sb_append16(self, A(1).l->p.str.s, A(1).l->p.str.n);
      return 0;
    }
    if (strcmp(name, "append") == 0) {
      char b[64];
      if (strstr(sig, "(Ljava/lang/String;)") || strstr(sig, "(Ljava/lang/CharSequence;)")) {
        obj *s = A(1).l;
        if (s && (s->kind == K_STRING || s->kind == K_SB)) sb_append16(self, s->p.str.s, s->p.str.n);
        else sb_append_c(self, "null");
      } else if (strstr(sig, "(I)")) { snprintf(b, sizeof b, "%d", A(1).i); sb_append_c(self, b); }
      else if (strstr(sig, "(J)")) { snprintf(b, sizeof b, "%lld", (long long)A(1).j); sb_append_c(self, b); }
      else if (strstr(sig, "(F)")) { fmt_float(b, sizeof b, A(1).f); sb_append_c(self, b); }
      else if (strstr(sig, "(D)")) { fmt_float(b, sizeof b, A(1).d); sb_append_c(self, b); }
      else if (strstr(sig, "(C)")) { const uint16_t c = (uint16_t)A(1).i; sb_append16(self, &c, 1); }
      else if (strstr(sig, "(Z)")) sb_append_c(self, A(1).i ? "true" : "false");
      else {
        obj *s = A(1).l;
        if (s && (s->kind == K_STRING || s->kind == K_SB)) sb_append16(self, s->p.str.s, s->p.str.n);
        else sb_append_c(self, s ? "<obj>" : "null");
      }
      ret->l = self;
      return 0;
    }
    if (IS("toString", "()Ljava/lang/String;")) { ret->l = new_string16(self->p.str.s, self->p.str.n); return 0; }
    if (IS("length", "()I")) { SETI(*ret, self->p.str.n); return 0; }
  }
  /* ---- lists ---- */
  if (k == K_LIST) {
    if (strcmp(name, "<init>") == 0) {
      if (strstr(sig, "(Ljava/util/Collection;)")) {
        obj *src = A(1).l;
        for (int32_t i = 0; src && src->kind == K_LIST && i < src->p.list.n; ++i) list_add(self, -1, src->p.list.v[i]);
      }
      return 0;
    }
    if (IS("add", "(Ljava/lang/Object;)Z")) {
      if (strstr(self->c->desc, "Set;") || (rt && strstr(rt->desc, "Set;"))) {
        for (int32_t i = 0; i < self->p.list.n; ++i)
          if (val_eq(self->p.list.v[i], A(1).l)) return 0; /* already there: false */
      }
      list_add(self, -1, A(1).l);
      SETI(*ret, 1);
      return 0;
    }
    if (IS("add", "(ILjava/lang/Object;)V")) { list_add(self, A(1).i, A(2).l); return 0; }
    if (IS("size", "()I")) { SETI(*ret, self->p.list.n); return 0; }
    if (IS("isEmpty", "()Z")) { SETI(*ret, self->p.list.n == 0); return 0; }
    if (IS("get", "(I)Ljava/lang/Object;") || IS("set", "(ILjava/lang/Object;)Ljava/lang/Object;") || IS("remove", "(I)Ljava/lang/Object;")) {
      const int32_t i = A(1).i;
      if (i < 0 || i >= self->p.list.n) {
        char msg[64];
        snprintf(msg, sizeof msg, "Index %d out of bounds for length %d", i, self->p.list.n);
        throw_new("Ljava/lang/IndexOutOfBoundsException;", msg);
        return 1;
      }
      ret->l = self->p.list.v[i];
      if (name[0] == 's') self->p.list.v[i] = A(2).l;
      if (name[0] == 'r') {
        memmove(self->p.list.v + i, self->p.list.v + i + 1, sizeof(obj *) * (size_t)(self->p.list.n - i - 1));
        self->p.list.n--;
      }
      return 0;
    }
    if (IS("clear", "()V")) { self->p.list.n = 0; return 0; }
    if (IS("remove", "(Ljava/lang/Object;)Z")) {
      for (int32_t i = 0; i < self->p.list.n; ++i)
        if (self->p.list.v[i] == A(1).l || val_eq(self->p.list.v[i], A(1).l)) {
          memmove(self->p.list.v + i, self->p.list.v + i + 1, sizeof(obj *) * (size_t)(self->p.list.n - i - 1));
          self->p.list.n--;
          SETI(*ret, 1);
          return 0;
        }
      return 0;
    }
    if (IS("addAll", "(Ljava/util/Collection;)Z")) {
      obj *src = A(1).l;
      for (int32_t i = 0; src && src->kind == K_LIST && i < src->p.list.n; ++i) list_add(self, -1, src->p.list.v[i]);
      SETI(*ret, 1);
      return 0;
    }
    if (IS("contains", "(Ljava/lang/Object;)Z") || IS("indexOf", "(Ljava/lang/Object;)I")) {
      int32_t at = -1;
      for (int32_t i = 0; i < self->p.list.n && at < 0; ++i)
        if (self->p.list.v[i] == A(1).l || val_eq(self->p.list.v[i], A(1).l)) at = i;
      SETI(*ret, name[0] == 'c' ? at >= 0 : at);
      return 0;
    }
    if (IS("iterator", "()Ljava/util/Iterator;") || IS("listIterator", "()Ljava/util/ListIterator;")) {
      obj *it = new_obj(find_class("Lbr/Iterator;"));
      it->p.iter.list = self;
      ret->l = it;
      return 0;
    }
    if (IS("toArray", "([Ljava/lang/Object;)[Ljava/lang/Object;") || IS("toArray", "()[Ljava/lang/Object;")) {
      obj *proto = nargs > 1 ? A(1).l : NULL;
      obj *a = new_array(proto ? proto->c->desc : "[Ljava/lang/Object;", self->p.list.n);
      memcpy(a->data, self->p.list.v, sizeof(obj *) * (size_t)self->p.list.n);
      ret->l = a;
      return 0;
    }
  }
  if (k == K_ITER) {
    obj *l = self->p.iter.list;
    if (IS("hasNext", "()Z")) { SETI(*ret, self->p.iter.pos < l->p.list.n); return 0; }
    if (IS("next", "()Ljava/lang/Object;")) {
      if (self->p.iter.pos >= l->p.list.n) { throw_new("Ljava/lang/IllegalStateException;", "next"); return 1; }
      ret->l = l->p.list.v[self->p.iter.pos++];
      return 0;
    }
  }
  /* ---- maps ---- */
  if (k == K_MAP) {
    if (strcmp(name, "<init>") == 0) return 0;
    if (IS("put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;")) { map_put(self, A(1).l, A(2).l, &ret->l); return 0; }
    if (IS("get", "(Ljava/lang/Object;)Ljava/lang/Object;")) { const int i = map_find(self, A(1).l); ret->l = i >= 0 ? self->p.map.v[i] : NULL; return 0; }
    if (IS("containsKey", "(Ljava/lang/Object;)Z")) { SETI(*ret, map_find(self, A(1).l) >= 0); return 0; }
    if (IS("size", "()I")) { SETI(*ret, self->p.map.n); return 0; }
    if (IS("clear", "()V")) { self->p.map.n = 0; return 0; }
    if (IS("remove", "(Ljava/lang/Object;)Ljava/lang/Object;")) {
      const int i = map_find(self, A(1).l);
      if (i < 0) return 0;
      ret->l = self->p.map.v[i];
      memmove(self->p.map.k + i, self->p.map.k + i + 1, sizeof(obj *) * (size_t)(self->p.map.n - i - 1));
      memmove(self->p.map.v + i, self->p.map.v + i + 1, sizeof(obj *) * (size_t)(self->p.map.n - i - 1));
      self->p.map.n--;
      return 0;
    }
  }
  /* ---- enums ---- */
  if (strcmp(decl, "Ljava/lang/Enum;") == 0 || k == K_ENUM) {
    if (strcmp(name, "<init>") == 0 && strcmp(sig, "(Ljava/lang/String;I)V") == 0) {
      self->p.en.name = A(1).l;
      self->p.en.ordinal = A(2).i;
      return 0;
    }
    if (IS("ordinal", "()I")) { SETI(*ret, self->p.en.ordinal); return 0; }
    if (IS("name", "()Ljava/lang/String;") || IS("toString", "()Ljava/lang/String;")) { ret->l = self->p.en.name; return 0; }
  }
  /* ---- throwables ---- */
  if (k == K_THROWABLE) {
    if (strcmp(name, "<init>") == 0) {
      if (strstr(sig, "(Ljava/lang/String;")) self->p.thr.msg = A(1).l;
      return 0;
    }
    if (IS("getMessage", "()Ljava/lang/String;")) { ret->l = self->p.thr.msg; return 0; }
    return neutral(sig, args, nargs, is_static, ret);
  }
  /* ---- ByteBuffer (big-endian unless told otherwise) ---- */
  if (strcmp(decl, "Ljava/nio/ByteBuffer;") == 0 && is_static && (IS("wrap", "([B)Ljava/nio/ByteBuffer;") || IS("allocate", "(I)Ljava/nio/ByteBuffer;"))) {
    obj *b = new_obj(find_class("Ljava/nio/ByteBuffer;"));
    b->p.buf.arr = name[0] == 'w' ? A(0).l : new_array("[B", A(0).i);
    ret->l = b;
    return 0;
  }
  if (k == K_BUFFER) {
    obj *arr = self->p.buf.arr;
    const uint8_t *d = (const uint8_t *)arr->data;
    int32_t at = self->p.buf.pos;
    const bool absolute = nargs > 1 && strncmp(sig, "(I)", 3) == 0;
    if (absolute) at = A(1).i;
    int width = 0;
    if (IS("getFloat", "()F") || IS("getFloat", "(I)F") || IS("getInt", "()I") || IS("getInt", "(I)I")) width = 4;
    else if (IS("getShort", "()S") || IS("getShort", "(I)S")) width = 2;
    else if (IS("get", "()B") || IS("get", "(I)B")) width = 1;
    else if (IS("getLong", "()J") || IS("getDouble", "()D")) width = 8;
    if (width) {
      if (at < 0 || at + width > arr->len) { throw_new("Ljava/lang/IndexOutOfBoundsException;", "buffer"); return 1; }
      uint64_t v = 0;
      for (int i = 0; i < width; ++i) v = self->p.buf.little ? v | ((uint64_t)d[at + i] << (8 * i)) : (v << 8) | d[at + i];
      if (width == 4) SETI(*ret, (uint32_t)v);
      else if (width == 2) SETI(*ret, (int16_t)v);
      else if (width == 1) SETI(*ret, (int8_t)v);
      else ret->j = (int64_t)v;
      if (!absolute) self->p.buf.pos += width;
      return 0;
    }
    if (IS("position", "()I")) { SETI(*ret, self->p.buf.pos); return 0; }
    if (strcmp(name, "position") == 0) { self->p.buf.pos = A(1).i; ret->l = self; return 0; }
    if (IS("remaining", "()I")) { SETI(*ret, arr->len - self->p.buf.pos); return 0; }
    if (IS("hasRemaining", "()Z")) { SETI(*ret, arr->len > self->p.buf.pos); return 0; }
    if (IS("limit", "()I") || IS("capacity", "()I")) { SETI(*ret, arr->len); return 0; }
    if (strcmp(name, "order") == 0 && nargs > 1) {
      self->p.buf.little = A(1).l == byte_order(true);
      ret->l = self;
      return 0;
    }
    if (IS("order", "()Ljava/nio/ByteOrder;")) { ret->l = byte_order(self->p.buf.little); return 0; }
    if (IS("array", "()[B")) { ret->l = arr; return 0; }
  }
  if (strcmp(decl, "Ljava/nio/ByteOrder;") == 0 && is_static && strcmp(name, "nativeOrder") == 0) {
    ret->l = byte_order(true);
    return 0;
  }
  /* ---- android.graphics RectF / PointF (plain float fields) ---- */
  if (self && (strcmp(rt->desc, "Landroid/graphics/RectF;") == 0 || strcmp(decl, "Landroid/graphics/RectF;") == 0)) {
    float *L = &lib_field(self, "left")->f, *T = &lib_field(self, "top")->f, *Rr = &lib_field(self, "right")->f, *B = &lib_field(self, "bottom")->f;
    obj *o = (nargs > 1 && strstr(sig, "(Landroid/graphics/RectF;")) ? A(1).l : NULL;
    if ((strcmp(name, "<init>") == 0 || strcmp(name, "set") == 0) && strstr(sig, "(FFFF)")) {
      *L = A(1).f, *T = A(2).f, *Rr = A(3).f, *B = A(4).f;
      return 0;
    }
    if ((strcmp(name, "<init>") == 0 || strcmp(name, "set") == 0) && o) {
      *L = lib_field(o, "left")->f, *T = lib_field(o, "top")->f, *Rr = lib_field(o, "right")->f, *B = lib_field(o, "bottom")->f;
      return 0;
    }
    if (strcmp(name, "<init>") == 0) return 0;
    if (IS("setEmpty", "()V")) { *L = *T = *Rr = *B = 0; return 0; }
    if (IS("width", "()F")) { SETF(*ret, *Rr - *L); return 0; }
    if (IS("height", "()F")) { SETF(*ret, *B - *T); return 0; }
    if (IS("centerX", "()F")) { SETF(*ret, (*L + *Rr) * 0.5f); return 0; }
    if (IS("centerY", "()F")) { SETF(*ret, (*T + *B) * 0.5f); return 0; }
    if (IS("isEmpty", "()Z")) { SETI(*ret, *L >= *Rr || *T >= *B); return 0; }
    if (IS("offset", "(FF)V")) { *L += A(1).f, *Rr += A(1).f, *T += A(2).f, *B += A(2).f; return 0; }
    if (IS("inset", "(FF)V")) { *L += A(1).f, *Rr -= A(1).f, *T += A(2).f, *B -= A(2).f; return 0; }
    if (IS("union", "(FF)V")) {
      const float px = A(1).f, py = A(2).f;
      if (px < *L) *L = px; else if (px > *Rr) *Rr = px;
      if (py < *T) *T = py; else if (py > *B) *B = py;
      return 0;
    }
    if (IS("union", "(FFFF)V") || (strcmp(name, "union") == 0 && o)) {
      const float l = o ? lib_field(o, "left")->f : A(1).f, t = o ? lib_field(o, "top")->f : A(2).f;
      const float r = o ? lib_field(o, "right")->f : A(3).f, b = o ? lib_field(o, "bottom")->f : A(4).f;
      if (l < r && t < b) {
        if (*L < *Rr && *T < *B) {
          if (*L > l) *L = l;
          if (*T > t) *T = t;
          if (*Rr < r) *Rr = r;
          if (*B < b) *B = b;
        } else {
          *L = l, *T = t, *Rr = r, *B = b;
        }
      }
      return 0;
    }
    if (IS("contains", "(FF)Z")) { SETI(*ret, *L < *Rr && *T < *B && A(1).f >= *L && A(1).f < *Rr && A(2).f >= *T && A(2).f < *B); return 0; }
    if (IS("sort", "()V")) {
      if (*L > *Rr) { const float t = *L; *L = *Rr; *Rr = t; }
      if (*T > *B) { const float t = *T; *T = *B; *B = t; }
      return 0;
    }
  }
  if (self && (strcmp(rt->desc, "Landroid/graphics/PointF;") == 0 || strcmp(decl, "Landroid/graphics/PointF;") == 0)) {
    float *X = &lib_field(self, "x")->f, *Y = &lib_field(self, "y")->f;
    if ((strcmp(name, "<init>") == 0 || strcmp(name, "set") == 0) && strstr(sig, "(FF)")) { *X = A(1).f, *Y = A(2).f; return 0; }
    if (strcmp(name, "<init>") == 0) return 0;
  }
  /* ---- everything else: platform services and logging ---- */
  if (br_trace()) fprintf(stderr, "default %s %s.%s%s\n", rt ? rt->desc : "?", decl, name, sig);
  return neutral(sig, args, nargs, is_static, ret);
#undef IS
#undef A
}

/* ============================================================================================
 * vm: interpreter
 * ============================================================================================ */

static uint16_t cu(const uint16_t *insns, uint32_t pc) { return insns[pc]; }

static bool find_handler(method *m, uint32_t pc, obj *exc, uint32_t *target) {
  const uint8_t *ci = m->code;
  const uint16_t tries = rd16(ci + 6);
  if (!tries) return false;
  const uint32_t insns_n = rd32(ci + 12);
  const uint8_t *t = ci + 16 + insns_n * 2;
  if (insns_n & 1) t += 2;
  const uint8_t *handlers = t + tries * 8;
  for (uint16_t i = 0; i < tries; ++i) {
    const uint32_t start = rd32(t + i * 8);
    const uint16_t count = rd16(t + i * 8 + 4), hoff = rd16(t + i * 8 + 6);
    if (pc < start || pc >= start + count) continue;
    const uint8_t *h = handlers + hoff;
    if (h >= m->x->d + m->x->n) return false;
    const int32_t size = sleb(&h);
    const int32_t n = size < 0 ? -size : size;
    for (int32_t k = 0; k < n && h < m->x->d + m->x->n; ++k) {
      const uint32_t type = uleb(&h), addr = uleb(&h);
      if (instance_of(exc, dex_type(m->x, type))) {
        *target = addr;
        return true;
      }
    }
    if (size <= 0) {
      *target = uleb(&h);
      return true;
    }
    return false;
  }
  return false;
}

/* Arguments into the callee's ins: wide values take two registers (value in the first). */
static int pack_args(const char *shorty, bool is_static, const uint32_t *regs_idx, int count, const slot *regs, slot *out) {
  int n = 0, r = 0;
  if (!is_static) out[n++] = regs[regs_idx[r++]];
  for (const char *p = shorty + 1; *p && r < count; ++p) {
    out[n++] = regs[regs_idx[r++]];
    if (*p == 'J' || *p == 'D') {
      out[n++].j = 0;
      r++;
    }
  }
  return n;
}

static int run(method *m, slot *args, int nargs, slot *ret) {
  const uint8_t *ci = m->code;
  const uint16_t nregs = rd16(ci), ins = rd16(ci + 2);
  const uint32_t insns_n = rd32(ci + 12);
  const uint16_t *I = (const uint16_t *)(ci + 16);
  dex *x = m->x;
  if (++V->depth > 400) {
    set_err("call depth exceeded in %s.%s", m->owner->desc, m->name);
    V->depth--;
    return 1;
  }
  slot *R = (slot *)calloc(nregs + 1, sizeof(slot));
  if (!R) abort();
  for (int i = 0; i < nargs && i < ins; ++i) R[nregs - ins + i] = args[i];
  slot result;
  result.j = 0;
  uint32_t pc = 0;
  int status = 0;
  ret->j = 0;

#define OP_A ((ins_w >> 8) & 0xf)
#define OP_B (ins_w >> 12)
#define OP_AA (ins_w >> 8)
#define FETCH(n) cu(I, pc + (n))
#define S16(v) ((int32_t)(int16_t)(v))
#define THROW_CHECK                                                                                                                  \
  do {                                                                                                                               \
    if (V->exc) goto handle_exc;                                                                                                     \
  } while (0)

  for (;;) {
    if (pc >= insns_n) {
      set_err("ran off the end of %s.%s", m->owner->desc, m->name);
      status = 1;
      break;
    }
    if (V->budget-- == 0) {
      set_err("instruction budget exhausted");
      status = 1;
      break;
    }
    if (g_alloc_total > g_alloc_limit) {
      V->budget = 0;
      set_err("memory limit reached");
      status = 1;
      break;
    }
    const uint16_t ins_w = FETCH(0);
    const uint8_t op = (uint8_t)ins_w;
    switch (op) {
    case 0x00: pc += 1; break;
    case 0x01: case 0x04: case 0x07: R[OP_A] = R[OP_B]; pc += 1; break;
    case 0x02: case 0x05: case 0x08: R[OP_AA] = R[FETCH(1)]; pc += 2; break;
    case 0x03: case 0x06: case 0x09: R[FETCH(1)] = R[FETCH(2)]; pc += 3; break;
    case 0x0a: case 0x0b: case 0x0c: R[OP_AA] = result; pc += 1; break;
    case 0x0d: R[OP_AA].j = 0; R[OP_AA].l = result.l; pc += 1; break;
    case 0x0e: goto done;
    case 0x0f: case 0x10: case 0x11: *ret = R[OP_AA]; goto done;
    case 0x12: { int32_t v = (int32_t)(ins_w >> 12); if (v & 8) v -= 16; SETI(R[OP_A], v); pc += 1; } break;
    case 0x13: SETI(R[OP_AA], S16(FETCH(1))); pc += 2; break;
    case 0x14: SETI(R[OP_AA], (uint32_t)FETCH(1) | ((uint32_t)FETCH(2) << 16)); pc += 3; break;
    case 0x15: SETI(R[OP_AA], (uint32_t)FETCH(1) << 16); pc += 2; break;
    case 0x16: R[OP_AA].j = S16(FETCH(1)); pc += 2; break;
    case 0x17: R[OP_AA].j = (int32_t)((uint32_t)FETCH(1) | ((uint32_t)FETCH(2) << 16)); pc += 3; break;
    case 0x18: R[OP_AA].j = (int64_t)((uint64_t)FETCH(1) | ((uint64_t)FETCH(2) << 16) | ((uint64_t)FETCH(3) << 32) | ((uint64_t)FETCH(4) << 48)); pc += 5; break;
    case 0x19: R[OP_AA].j = (int64_t)((uint64_t)FETCH(1) << 48); pc += 2; break;
    case 0x1a: R[OP_AA].l = str_intern(x, FETCH(1)); pc += 2; break;
    case 0x1b: R[OP_AA].l = str_intern(x, (uint32_t)FETCH(1) | ((uint32_t)FETCH(2) << 16)); pc += 3; break;
    case 0x1c: R[OP_AA].l = new_obj(find_class(dex_type(x, FETCH(1)))); pc += 2; break; /* a stand-in Class object */
    case 0x1d: case 0x1e: pc += 1; break;
    case 0x1f: pc += 2; break; /* check-cast: trusted */
    case 0x20: { const uint16_t w = FETCH(1); SETI(R[OP_A], instance_of(R[OP_B].l, dex_type(x, w))); pc += 2; } break;
    case 0x21: {
      obj *a = R[OP_B].l;
      if (!a) { throw_new("Ljava/lang/NullPointerException;", "array-length"); goto handle_exc; }
      SETI(R[OP_A], a->len);
      pc += 1;
    } break;
    case 0x22: {
      cls *c = find_class(dex_type(x, FETCH(1)));
      if (!c->native && init_class(c)) goto handle_exc;
      R[OP_AA].l = new_obj(c);
      pc += 2;
    } break;
    case 0x23: {
      const int32_t n = R[OP_B].i;
      if (n < 0) { throw_new("Ljava/lang/NegativeArraySizeException;", NULL); goto handle_exc; }
      R[OP_A].l = new_array(dex_type(x, FETCH(1)), n);
      pc += 2;
    } break;
    case 0x24: case 0x25: {
      const char *t = dex_type(x, FETCH(1));
      uint32_t regs[256];
      int count;
      if (op == 0x24) {
        count = ins_w >> 12;
        const uint16_t w = FETCH(2);
        regs[0] = w & 0xf, regs[1] = (w >> 4) & 0xf, regs[2] = (w >> 8) & 0xf, regs[3] = (w >> 12) & 0xf, regs[4] = (ins_w >> 8) & 0xf;
      } else {
        count = OP_AA;
        for (int i = 0; i < count; ++i) regs[i] = FETCH(2) + (uint32_t)i;
      }
      obj *a = new_array(t, count);
      const size_t es = elem_size(a->elem);
      for (int i = 0; i < count; ++i) memcpy((uint8_t *)a->data + es * (size_t)i, &R[regs[i]], es);
      result.j = 0;
      result.l = a;
      pc += 3;
    } break;
    case 0x26: {
      const int32_t off = (int32_t)((uint32_t)FETCH(1) | ((uint32_t)FETCH(2) << 16));
      const uint16_t *pl = I + pc + off;
      obj *a = R[OP_AA].l;
      if (!a) { throw_new("Ljava/lang/NullPointerException;", "fill-array-data"); goto handle_exc; }
      const uint16_t width = pl[1];
      const uint32_t size = (uint32_t)pl[2] | ((uint32_t)pl[3] << 16);
      if ((int32_t)size > a->len) { throw_new("Ljava/lang/ArrayIndexOutOfBoundsException;", NULL); goto handle_exc; }
      memcpy(a->data, pl + 4, (size_t)width * size);
      pc += 3;
    } break;
    case 0x27:
      if (br_trace()) fprintf(stderr, "throw in %s.%s%s\n", m->owner->desc, m->name, m->sig);
      /* A service singleton that was never started ("call init() first"): the game would have
       * started it, so its getter hands out a blank instance instead of failing. Matched by shape
       * (a static, argument-less getter of its own class throwing IllegalStateException), not by
       * name, since those names are obfuscated. */
      if ((m->access & 0x8) && strncmp(m->sig, "()", 2) == 0 && strcmp(m->sig + 2, m->owner->desc) == 0 && R[OP_AA].l &&
          is_subclass(R[OP_AA].l->c, "Ljava/lang/IllegalStateException;")) {
        ret->j = 0;
        ret->l = new_obj(m->owner);
        goto done;
      }
      V->exc = R[OP_AA].l; if (!V->exc) throw_new("Ljava/lang/NullPointerException;", "throw null"); goto handle_exc;
    case 0x28: pc += (uint32_t)(int32_t)(int8_t)(ins_w >> 8); break;
    case 0x29: pc += (uint32_t)S16(FETCH(1)); break;
    case 0x2a: pc += (uint32_t)((uint32_t)FETCH(1) | ((uint32_t)FETCH(2) << 16)); break;
    case 0x2b: case 0x2c: {
      const int32_t off = (int32_t)((uint32_t)FETCH(1) | ((uint32_t)FETCH(2) << 16));
      const uint16_t *pl = I + pc + off;
      const int32_t v = R[OP_AA].i;
      const uint16_t n = pl[1];
      uint32_t next = 3;
      if (op == 0x2b) {
        const int32_t first = (int32_t)((uint32_t)pl[2] | ((uint32_t)pl[3] << 16));
        const int64_t i = (int64_t)v - first;
        if (i >= 0 && i < n) next = (uint32_t)((uint32_t)pl[4 + i * 2] | ((uint32_t)pl[5 + i * 2] << 16));
      } else {
        for (uint16_t i = 0; i < n; ++i) {
          const int32_t key = (int32_t)((uint32_t)pl[2 + i * 2] | ((uint32_t)pl[3 + i * 2] << 16));
          if (key == v) {
            next = (uint32_t)pl[2 + n * 2 + i * 2] | ((uint32_t)pl[3 + n * 2 + i * 2] << 16);
            break;
          }
        }
      }
      pc += next;
    } break;
    case 0x2d: case 0x2e: {
      const uint16_t w = FETCH(1);
      const float a = R[w & 0xff].f, b = R[w >> 8].f;
      SETI(R[OP_AA], a > b ? 1 : a == b ? 0 : a < b ? -1 : (op == 0x2e ? 1 : -1));
      pc += 2;
    } break;
    case 0x2f: case 0x30: {
      const uint16_t w = FETCH(1);
      const double a = R[w & 0xff].d, b = R[w >> 8].d;
      SETI(R[OP_AA], a > b ? 1 : a == b ? 0 : a < b ? -1 : (op == 0x30 ? 1 : -1));
      pc += 2;
    } break;
    case 0x31: {
      const uint16_t w = FETCH(1);
      const int64_t a = R[w & 0xff].j, b = R[w >> 8].j;
      SETI(R[OP_AA], a > b ? 1 : a == b ? 0 : -1);
      pc += 2;
    } break;
    case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37: {
      bool t;
      const slot a = R[OP_A], b = R[OP_B];
      switch (op) {
      case 0x32: t = a.j == b.j; break; /* refs and ints alike */
      case 0x33: t = a.j != b.j; break;
      case 0x34: t = a.i < b.i; break;
      case 0x35: t = a.i >= b.i; break;
      case 0x36: t = a.i > b.i; break;
      default: t = a.i <= b.i; break;
      }
      pc += t ? (uint32_t)S16(FETCH(1)) : 2;
    } break;
    case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d: {
      bool t;
      const slot a = R[OP_AA];
      switch (op) {
      case 0x38: t = a.j == 0; break;
      case 0x39: t = a.j != 0; break;
      case 0x3a: t = a.i < 0; break;
      case 0x3b: t = a.i >= 0; break;
      case 0x3c: t = a.i > 0; break;
      default: t = a.i <= 0; break;
      }
      pc += t ? (uint32_t)S16(FETCH(1)) : 2;
    } break;
    case 0x44: case 0x45: case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a:
    case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f: case 0x50: case 0x51: {
      const uint16_t w = FETCH(1);
      obj *a = R[w & 0xff].l;
      const int32_t i = R[w >> 8].i;
      if (!a) { throw_new("Ljava/lang/NullPointerException;", "array access"); goto handle_exc; }
      if (i < 0 || i >= a->len) { throw_new("Ljava/lang/ArrayIndexOutOfBoundsException;", NULL); goto handle_exc; }
      uint8_t *p = (uint8_t *)a->data;
      const bool put = op >= 0x4b;
      const int t = put ? op - 0x4b : op - 0x44;
      slot *r = &R[OP_AA];
      switch (t) {
      case 0: if (put) memcpy(p + 4 * (size_t)i, &r->i, 4); else { int32_t v; memcpy(&v, p + 4 * (size_t)i, 4); SETI(*r, v); } break;
      case 1: if (put) memcpy(p + 8 * (size_t)i, &r->j, 8); else memcpy(&r->j, p + 8 * (size_t)i, 8); break;
      case 2: if (put) ((obj **)p)[i] = r->l; else { r->j = 0; r->l = ((obj **)p)[i]; } break;
      case 3: if (put) p[i] = (uint8_t)(r->i != 0); else SETI(*r, p[i]); break;
      case 4: if (put) p[i] = (uint8_t)r->i; else SETI(*r, (int8_t)p[i]); break;
      case 5: if (put) ((uint16_t *)p)[i] = (uint16_t)r->i; else SETI(*r, ((uint16_t *)p)[i]); break;
      default: if (put) ((int16_t *)p)[i] = (int16_t)r->i; else SETI(*r, ((int16_t *)p)[i]); break;
      }
      pc += 2;
    } break;
    case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58:
    case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: {
      field *f = resolve_field(x, FETCH(1), false);
      if (!f) { status = 1; goto out; }
      obj *o = R[OP_B].l;
      if (!o) { throw_new("Ljava/lang/NullPointerException;", f->name); goto handle_exc; }
      if (!o->f || f->index >= o->c->slots) { set_err("field %s not on %s", f->name, o->c->desc); status = 1; goto out; }
      const bool put = op >= 0x59;
      const int t = put ? op - 0x59 : op - 0x52;
      if (put) {
        o->f[f->index] = R[OP_A];
        if (t == 3) SETI(o->f[f->index], R[OP_A].i != 0);
        else if (t == 4) SETI(o->f[f->index], (int8_t)R[OP_A].i);
        else if (t == 5) SETI(o->f[f->index], (uint16_t)R[OP_A].i);
        else if (t == 6) SETI(o->f[f->index], (int16_t)R[OP_A].i);
      } else {
        R[OP_A] = o->f[f->index];
      }
      pc += 2;
    } break;
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66:
    case 0x67: case 0x68: case 0x69: case 0x6a: case 0x6b: case 0x6c: case 0x6d: {
      field *f = resolve_field(x, FETCH(1), true);
      if (!f) { status = 1; goto out; }
      if (init_class(f->owner)) goto handle_exc;
      if (op >= 0x67) f->value = R[OP_AA];
      else R[OP_AA] = f->value;
      pc += 2;
    } break;
    case 0x6e: case 0x6f: case 0x70: case 0x71: case 0x72:
    case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: {
      const bool range = op >= 0x74;
      const int kind = (range ? op - 0x74 : op - 0x6e);
      const uint32_t midx = FETCH(1);
      uint32_t regs[256];
      int count;
      if (!range) {
        count = ins_w >> 12;
        const uint16_t w = FETCH(2);
        regs[0] = w & 0xf, regs[1] = (w >> 4) & 0xf, regs[2] = (w >> 8) & 0xf, regs[3] = (w >> 12) & 0xf, regs[4] = (ins_w >> 8) & 0xf;
      } else {
        count = OP_AA;
        for (int i = 0; i < count; ++i) regs[i] = FETCH(2) + (uint32_t)i;
      }
      const char *shorty = midx < x->meth_n ? proto_shorty(x, rd16(x->d + x->meth_off + midx * 8 + 2)) : "V";
      slot a[260];
      const int n = pack_args(shorty, kind == INV_STATIC, regs, count, R, a);
      result.j = 0;
      if (invoke(m, kind, midx, a, n, &result)) {
        if (!V->exc) { status = 1; goto out; }
        goto handle_exc;
      }
      pc += 3;
    } break;
    /* unary */
    case 0x7b: SETI(R[OP_A], 0u - R[OP_B].u); pc += 1; break;
    case 0x7c: SETI(R[OP_A], ~R[OP_B].u); pc += 1; break;
    case 0x7d: R[OP_A].j = (int64_t)(0ull - (uint64_t)R[OP_B].j); pc += 1; break;
    case 0x7e: R[OP_A].j = ~R[OP_B].j; pc += 1; break;
    case 0x7f: SETF(R[OP_A], -R[OP_B].f); pc += 1; break;
    case 0x80: R[OP_A].d = -R[OP_B].d; pc += 1; break;
    case 0x81: R[OP_A].j = R[OP_B].i; pc += 1; break;
    case 0x82: SETF(R[OP_A], (float)R[OP_B].i); pc += 1; break;
    case 0x83: R[OP_A].d = (double)R[OP_B].i; pc += 1; break;
    case 0x84: SETI(R[OP_A], (int32_t)R[OP_B].j); pc += 1; break;
    case 0x85: SETF(R[OP_A], (float)R[OP_B].j); pc += 1; break;
    case 0x86: R[OP_A].d = (double)R[OP_B].j; pc += 1; break;
    case 0x87: SETI(R[OP_A], f2i(R[OP_B].f)); pc += 1; break;
    case 0x88: R[OP_A].j = f2l(R[OP_B].f); pc += 1; break;
    case 0x89: R[OP_A].d = (double)R[OP_B].f; pc += 1; break;
    case 0x8a: SETI(R[OP_A], d2i(R[OP_B].d)); pc += 1; break;
    case 0x8b: R[OP_A].j = f2l(R[OP_B].d); pc += 1; break;
    case 0x8c: SETF(R[OP_A], (float)R[OP_B].d); pc += 1; break;
    case 0x8d: SETI(R[OP_A], (int8_t)R[OP_B].i); pc += 1; break;
    case 0x8e: SETI(R[OP_A], (uint16_t)R[OP_B].i); pc += 1; break;
    case 0x8f: SETI(R[OP_A], (int16_t)R[OP_B].i); pc += 1; break;
    default: {
      /* binary operations: 23x (90-af), 2addr (b0-cf), lit16 (d0-d7), lit8 (d8-e2) */
      int dst, family, sub;
      slot a, b;
      if (op >= 0x90 && op <= 0xcf) {
        const bool two = op >= 0xb0;
        const int o = two ? op - 0xb0 : op - 0x90;
        if (o < 11) family = 0, sub = o;
        else if (o < 22) family = 1, sub = o - 11;
        else if (o < 27) family = 2, sub = o - 22;
        else family = 3, sub = o - 27;
        if (two) {
          dst = OP_A;
          a = R[OP_A];
          b = R[OP_B];
          pc += 1;
        } else {
          const uint16_t w = FETCH(1);
          dst = OP_AA;
          a = R[w & 0xff];
          b = R[w >> 8];
          pc += 2;
        }
        /* long shifts take an int count */
      } else if (op >= 0xd0 && op <= 0xd7) {
        family = 0;
        sub = op - 0xd0;
        dst = OP_A;
        a = R[OP_B];
        SETI(b, S16(FETCH(1)));
        if (sub == 1) { slot t = a; a = b; b = t; sub = 1; } /* rsub: lit - v */
        pc += 2;
      } else if (op >= 0xd8 && op <= 0xe2) {
        family = 0;
        sub = op - 0xd8;
        const uint16_t w = FETCH(1);
        dst = OP_AA;
        a = R[w & 0xff];
        SETI(b, (int32_t)(int8_t)(w >> 8));
        if (sub == 1) { slot t = a; a = b; b = t; }
        pc += 2;
      } else {
        set_err("unsupported opcode 0x%02x in %s.%s", op, m->owner->desc, m->name);
        status = 1;
        goto out;
      }
      slot r;
      r.j = 0;
      if (family == 0) {
        const uint32_t x1 = a.u, y1 = b.u;
        switch (sub) {
        case 0: SETI(r, x1 + y1); break;
        case 1: SETI(r, x1 - y1); break;
        case 2: SETI(r, x1 * y1); break;
        case 3: case 4:
          if (b.i == 0) { throw_new("Ljava/lang/ArithmeticException;", "divide by zero"); goto handle_exc; }
          if (a.i == INT32_MIN && b.i == -1) SETI(r, sub == 3 ? INT32_MIN : 0);
          else SETI(r, sub == 3 ? a.i / b.i : a.i % b.i);
          break;
        case 5: SETI(r, x1 & y1); break;
        case 6: SETI(r, x1 | y1); break;
        case 7: SETI(r, x1 ^ y1); break;
        case 8: SETI(r, x1 << (y1 & 31)); break;
        case 9: SETI(r, a.i >> (y1 & 31)); break;
        default: SETI(r, x1 >> (y1 & 31)); break;
        }
      } else if (family == 1) {
        const uint64_t x1 = (uint64_t)a.j, y1 = (uint64_t)b.j;
        const int sh = b.i & 63;
        switch (sub) {
        case 0: r.j = (int64_t)(x1 + y1); break;
        case 1: r.j = (int64_t)(x1 - y1); break;
        case 2: r.j = (int64_t)(x1 * y1); break;
        case 3: case 4:
          if (b.j == 0) { throw_new("Ljava/lang/ArithmeticException;", "divide by zero"); goto handle_exc; }
          if (a.j == INT64_MIN && b.j == -1) r.j = sub == 3 ? INT64_MIN : 0;
          else r.j = sub == 3 ? a.j / b.j : a.j % b.j;
          break;
        case 5: r.j = (int64_t)(x1 & y1); break;
        case 6: r.j = (int64_t)(x1 | y1); break;
        case 7: r.j = (int64_t)(x1 ^ y1); break;
        case 8: r.j = (int64_t)(x1 << sh); break;
        case 9: r.j = a.j >> sh; break;
        default: r.j = (int64_t)(x1 >> sh); break;
        }
      } else if (family == 2) {
        const float x1 = a.f, y1 = b.f;
        switch (sub) {
        case 0: SETF(r, x1 + y1); break;
        case 1: SETF(r, x1 - y1); break;
        case 2: SETF(r, x1 * y1); break;
        case 3: SETF(r, x1 / y1); break;
        default: SETF(r, fmodf(x1, y1)); break;
        }
      } else {
        const double x1 = a.d, y1 = b.d;
        switch (sub) {
        case 0: r.d = x1 + y1; break;
        case 1: r.d = x1 - y1; break;
        case 2: r.d = x1 * y1; break;
        case 3: r.d = x1 / y1; break;
        default: r.d = fmod(x1, y1); break;
        }
      }
      R[dst] = r;
    } break;
    }
    continue;

  handle_exc: {
    uint32_t target;
    if (V->exc && find_handler(m, pc, V->exc, &target)) {
      result.j = 0;
      result.l = V->exc; /* for move-exception */
      V->exc = NULL;
      pc = target;
      continue;
    }
    status = 1;
    goto out;
  }
  }
done:
  status = 0;
out:
  free(R);
  V->depth--;
  return status;
#undef OP_A
#undef OP_B
#undef OP_AA
#undef FETCH
#undef S16
#undef THROW_CHECK
}

/* ============================================================================================
 * import: running the game's world loader
 * ============================================================================================ */

/* The level code is found by shape rather than by its obfuscated names, which change with every
 * version of the game, so newer versions work without a change here:
 *   - the world loader is the static (int) -> world method whose world has an (int) -> level method,
 *     a level being the class with a float array (medal values) and two positions (start, finish);
 *   - the loader's class keeps the world numbers in its static int arrays;
 *   - a world keeps its levels in a list, and a level keeps its segments in a list one object down.
 * The shape is the same in every version seen from 8.30.1 to 8.33.0 (older ones build levels differently). */
typedef struct {
  cls *worlds;
  method *load, *get;
  const char *vec; /* the position class */
} level_code;

#define BR_LEVEL_CODE_ERROR                                                                                    \
  "This APK's levels could not be read: its level code was not found. The track import needs Bike Race 8.32.0 " \
  "to " BR_NEWEST_VERSION ". To use bikes from an older version or a mod, import one of those first, then use Add bikes from APK."

static method *method_by_name(cls *c, const char *name, const char *params) {
  for (cls *k = c; k; k = k->super)
    for (int i = 0; i < k->m_n; ++i)
      if (strcmp(k->m[i].name, name) == 0 && strncmp(k->m[i].sig, params, strlen(params)) == 0 && k->m[i].code) return &k->m[i];
  return NULL;
}

static slot *obj_field(obj *o, const char *name) {
  if (!o || !o->f) return NULL;
  for (cls *c = o->c; c; c = c->super)
    for (int i = 0; i < c->inf_n; ++i)
      if (strcmp(c->inf[i].name, name) == 0) return &o->f[c->inf[i].index];
  return NULL;
}

/* An object's n-th field of a type, in declaration order. */
static slot *obj_nth(obj *o, const char *type, int n) {
  if (!o || !o->f) return NULL;
  for (cls *c = o->c; c; c = c->super)
    for (int i = 0; i < c->inf_n; ++i)
      if (strcmp(c->inf[i].type, type) == 0 && n-- == 0) return &o->f[c->inf[i].index];
  return NULL;
}

static void put_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}
static void put_bef(uint8_t *p, float f) {
  uint32_t v;
  memcpy(&v, &f, 4);
  put_be32(p, v);
}

static float vec_x(obj *v) { slot *s = obj_nth(v, "F", 0); return s ? s->f : 0.f; }
static float vec_y(obj *v) { slot *s = obj_nth(v, "F", 1); return s ? s->f : 0.f; }
static void put_vec(uint8_t *p, obj *o, const char *vec, int n) {
  slot *v = obj_nth(o, vec, n);
  put_bef(p, v && v->l ? vec_x(v->l) : 0.f);
  put_bef(p + 4, v && v->l ? vec_y(v->l) : 0.f);
}

/* A position: two floats and nothing else. */
static bool is_vec_class(cls *c) {
  if (c->native || c->inf_n != 2) return false;
  return strcmp(c->inf[0].type, "F") == 0 && strcmp(c->inf[1].type, "F") == 0;
}

/* The position class of a level (a float array and two positions), or NULL if `c` is not one. */
static const char *level_vec(cls *c) {
  if (c->native) return NULL;
  bool values = false;
  for (int i = 0; i < c->inf_n; ++i) values = values || strcmp(c->inf[i].type, "[F") == 0;
  if (!values) return NULL;
  for (int i = 0; i < c->inf_n; ++i) {
    if (c->inf[i].type[0] != 'L' || !is_vec_class(find_class(c->inf[i].type))) continue;
    for (int k = i + 1; k < c->inf_n; ++k)
      if (strcmp(c->inf[k].type, c->inf[i].type) == 0) return c->inf[i].type;
  }
  return NULL;
}

static int32_t list_len(const obj *o) { return o && o->kind == K_LIST ? o->p.list.n : -1; }

static bool find_level_code(level_code *lc) {
  memset(lc, 0, sizeof *lc);
  int best = -1;
  for (int d = 0; d < V->dex_n; ++d) {
    const dex *x = &V->dexes[d];
    for (uint32_t i = 0; i < x->meth_n; ++i) {
      const uint8_t *mi = x->d + x->meth_off + i * 8;
      const uint32_t proto = rd16(mi + 2);
      if (strcmp(proto_shorty(x, proto), "LI") != 0) continue;
      cls *world = find_class(proto_ret(x, proto));
      if (world->native) continue;
      method *get = NULL;
      const char *vec = NULL;
      for (int k = 0; k < world->m_n && !vec; ++k) {
        method *m = &world->m[k];
        if ((m->access & 0x8) || !m->code || strcmp(m->shorty, "LI") != 0) continue;
        vec = level_vec(find_class(strchr(m->sig, ')') + 1));
        get = m;
      }
      if (!vec) continue;
      cls *worlds = find_class(dex_type(x, rd16(mi)));
      const char *name = dex_str(x, rd32(mi + 4));
      char *sig = proto_sig(x, proto);
      method *load = worlds->native ? NULL : class_method(worlds, name, sig);
      if (!load || !(load->access & 0x8) || !load->code) continue;
      int lists = 0;
      for (int k = 0; k < worlds->sf_n; ++k) lists += strcmp(worlds->sf[k].type, "[I") == 0;
      if (lists <= best) continue;
      best = lists;
      lc->worlds = worlds;
      lc->load = load;
      lc->get = get;
      lc->vec = vec;
    }
  }
  return best > 0;
}

/* The world numbers: the longest of the class's lists (all worlds, in order), then any only another has.
 * 999 and up are the player's own levels and live events, which have no tracks in the APK. */
static int world_ids(const level_code *lc, int32_t *out, int max) {
  const obj *longest = NULL;
  for (int i = 0; i < lc->worlds->sf_n; ++i) {
    const obj *o = strcmp(lc->worlds->sf[i].type, "[I") == 0 ? lc->worlds->sf[i].value.l : NULL;
    if (o && (!longest || o->len > longest->len)) longest = o;
  }
  int n = 0;
  for (int i = -1; longest && i < lc->worlds->sf_n; ++i) {
    const obj *o = i < 0 ? longest : strcmp(lc->worlds->sf[i].type, "[I") == 0 ? lc->worlds->sf[i].value.l : NULL;
    for (int32_t k = 0; o && k < o->len && n < max; ++k) {
      const int32_t w = ((const int32_t *)o->data)[k];
      bool have = w < 1 || w >= 999;
      for (int j = 0; j < n && !have; ++j) have = out[j] == w;
      if (!have) out[n++] = w;
    }
  }
  return n;
}

/* The n-th object field an object has, its class's own first and then the inherited ones; `*o` is its
 * value. False past the last. */
static bool ref_field(const obj *of, int n, obj **o) {
  for (cls *c = of && of->f ? of->c : NULL; c; c = c->super)
    for (int i = 0; i < c->inf_n; ++i)
      if (c->inf[i].type[0] == 'L' && n-- == 0) {
        *o = of->f[c->inf[i].index].l;
        return true;
      }
  return false;
}

/* A level's segment list: the list, in one of the objects the level holds, of objects with at least
 * four positions (the line's ends and its dirt-side corners). */
static obj *level_segments(obj *level, const char *vec) {
  obj *h, *o;
  for (int i = 0; ref_field(level, i, &h); ++i) {
    if (!h || h->c->native) continue;
    for (int k = 0; ref_field(h, k, &o); ++k)
      if (list_len(o) > 0 && obj_nth(o->p.list.v[0], vec, 3)) return o;
  }
  return NULL;
}

/* Keep the geometry that the game's track renderer prepares on each source
 * segment. c/d are its exact dirt-side corners; g controls which segment
 * classes receive a dirt wall or yellow end cap. */
static bool write_level_visual(obj *segs, const char *vec, const char *track_path) {
  const int32_t count = segs->p.list.n;
  const size_t record_size = 36;
  const size_t size = 8 + record_size * (size_t)count;
  uint8_t *buf = (uint8_t *)zalloc(size);
  if (!buf) return false;
  memcpy(buf, "BRVS", 4);
  put_be32(buf + 4, (uint32_t)count);
  for (int32_t i = 0; i < count; ++i) {
    obj *s = segs->p.list.v[i];
    slot *type = obj_nth(s, "I", 1);
    uint8_t *o = buf + 8 + record_size * (size_t)i;
    for (int k = 0; k < 4; ++k) put_vec(o + 8 * k, s, vec, k);
    put_be32(o + 32, type ? (uint32_t)type->i : 0u);
  }

  char visual_path[1200];
  const int n = snprintf(visual_path, sizeof visual_path, "%s.visual", track_path);
  FILE *f = n > 0 && (size_t)n < sizeof visual_path ? fopen(visual_path, "wb") : NULL;
  const bool ok = f && fwrite(buf, 1, size, f) == size;
  if (f) fclose(f);
  free(buf);
  return ok;
}

/* Writes one level in the dumper's layout; returns its segment count or -1. */
static int write_level(obj *level, const char *vec, const char *path) {
  obj *segs = level_segments(level, vec);
  if (!segs) return -1;
  const size_t size = 40 + 16 * (size_t)segs->p.list.n;
  uint8_t *buf = (uint8_t *)zalloc(size);
  put_bef(buf, 36.f);
  put_be32(buf + 4, 0);
  put_bef(buf + 8, 0.f);
  slot *values = obj_nth(level, "[F", 0);
  obj *vals = values ? values->l : NULL;
  for (int i = 0; i < 3; ++i) put_bef(buf + 12 + i * 4, vals && i < vals->len ? ((float *)vals->data)[i] : 0.f);
  put_vec(buf + 24, level, vec, 0); /* start */
  put_vec(buf + 32, level, vec, 1); /* finish */
  for (int32_t i = 0; i < segs->p.list.n; ++i) {
    uint8_t *o = buf + 40 + 16 * (size_t)i;
    put_vec(o, segs->p.list.v[i], vec, 0);
    put_vec(o + 8, segs->p.list.v[i], vec, 1);
  }
  FILE *f = fopen(path, "wb");
  const bool ok = f && fwrite(buf, 1, size, f) == size;
  if (f) fclose(f);
  free(buf);
  if (!ok || !write_level_visual(segs, vec, path)) return -1;
  return segs->p.list.n;
}

static void describe_exc(char *out, size_t n) {
  char msg[160] = "";
  if (V->exc && V->exc->kind == K_THROWABLE) str_ascii(V->exc->p.thr.msg, msg, sizeof msg);
  snprintf(out, n, "%s%s%s", V->exc ? V->exc->c->desc : "error", msg[0] ? ": " : "", msg);
}

static int import_tracks(const char *out_dir, const br_import_options *opt, char *error, size_t error_size) {
  level_code lc;
  if (!find_level_code(&lc)) {
    snprintf(error, error_size, "%s", BR_LEVEL_CODE_ERROR);
    return -1;
  }
  if (br_trace()) fprintf(stderr, "[br-import] level code: %s%s%s, position %s\n", lc.worlds->desc, lc.load->name, lc.load->sig, lc.vec);
  if (init_class(lc.worlds)) {
    char e[200];
    describe_exc(e, sizeof e);
    snprintf(error, error_size, "The game's world list failed to load (%s%s%s).", e, g_err[0] ? "; " : "", g_err);
    return -1;
  }
  int32_t wids[256];
  const int world_n = world_ids(&lc, wids, 256);
  if (!world_n) {
    snprintf(error, error_size, "%s", BR_LEVEL_CODE_ERROR);
    return -1;
  }
  char dir[1100], path[1200];
  snprintf(dir, sizeof dir, "%s/tracks", out_dir);
  br_mkdir(out_dir);
  br_mkdir(dir);
  /* The list is written once the levels are in: an import that fails leaves the last one's alone. */
  char *lines = (char *)zalloc(64 * 4096);
  size_t lines_n = 0;
  int written = 0, failed = 0;
  char first_fail[300] = "";
  for (int w = 0; w < world_n; ++w) {
    const int32_t world = wids[w];
    if (opt && opt->progress) {
      char msg[64];
      snprintf(msg, sizeof msg, "World %d", world);
      opt->progress(opt->user, 0.1f + 0.85f * (float)w / (float)world_n, msg);
    }
    slot a[2], r;
    SETI(a[0], world);
    V->exc = NULL;
    g_err[0] = 0;
    V->budget = 400000000ull;
    if (run(lc.load, a, 1, &r) || !r.l) {
      char e[200];
      describe_exc(e, sizeof e);
      if (!first_fail[0]) snprintf(first_fail, sizeof first_fail, "world %d: %s%s%s", world, e, g_err[0] ? "; " : "", g_err);
      failed++;
      continue;
    }
    obj *world_obj = r.l;
    int32_t count = -1;
    obj *levels;
    for (int i = 0; count < 0 && ref_field(world_obj, i, &levels); ++i) count = list_len(levels);
    if (count <= 0) {
      if (!first_fail[0]) snprintf(first_fail, sizeof first_fail, "world %d: no levels", world);
      failed++;
    }
    for (int32_t l = 0; l < count; ++l) {
      slot ga[2], lv;
      ga[0].l = world_obj;
      SETI(ga[1], l);
      V->exc = NULL;
      char name[48];
      snprintf(name, sizeof name, "w%d_l%d.brtrack", world, l);
      snprintf(path, sizeof path, "%s/%s", dir, name);
      const int segs = run(lc.get, ga, 2, &lv) || !lv.l ? -1 : write_level(lv.l, lc.vec, path);
      if (segs < 0 || lines_n + 64 > 64 * 4096) {
        if (!first_fail[0]) snprintf(first_fail, sizeof first_fail, "world %d level %d", world, l + 1);
        failed++;
        continue;
      }
      lines_n += (size_t)snprintf(lines + lines_n, 64, "%d\t%d\t%s\t%d\n", world, l, name, segs);
      written++;
    }
  }
  if (written == 0) {
    free(lines);
    snprintf(error, error_size, "No tracks could be generated (%s).", first_fail[0] ? first_fail : "unknown error");
    return -1;
  }
  snprintf(path, sizeof path, "%s/index.txt", dir);
  FILE *index = fopen(path, "w");
  const bool saved = index && fwrite(lines, 1, lines_n, index) == lines_n;
  if (index) fclose(index);
  free(lines);
  if (!saved) {
    snprintf(error, error_size, "Cannot write to %s.", dir);
    return -1;
  }
  if (failed && error) snprintf(error, error_size, "%d level(s) failed (%s)", failed, first_fail);
  return written;
}

/* ============================================================================================
 * icon -> thumbnail
 * ============================================================================================ */

static void sample_bilinear(const uint8_t *img, int w, int h, float x, float y, float out[4]) {
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x > w - 1) x = (float)(w - 1);
  if (y > h - 1) y = (float)(h - 1);
  const int x0 = (int)x, y0 = (int)y, x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
  const float fx = x - x0, fy = y - y0;
  for (int c = 0; c < 4; ++c) {
    const float a = img[(y0 * w + x0) * 4 + c], b = img[(y0 * w + x1) * 4 + c], d = img[(y1 * w + x0) * 4 + c], e = img[(y1 * w + x1) * 4 + c];
    out[c] = (a * (1 - fx) + b * fx) * (1 - fy) + (d * (1 - fx) + e * fx) * fy;
  }
}

static void png_out(void *ctx, void *data, int size) {
  FILE *f = (FILE *)ctx;
  fwrite(data, 1, (size_t)size, f);
}

/* 460x215 card: the icon centred on a blurred, darkened copy of itself. */
static bool write_thumbnail(const uint8_t *png, size_t png_size, const char *path) {
  int w, h, n;
  uint8_t *icon = stbi_load_from_memory(png, (int)png_size, &w, &h, &n, 4);
  if (!icon) return false;
  const int W = 460, H = 215, S = 195;
  uint8_t *bg = (uint8_t *)zalloc((size_t)W * H * 4);
  /* background: the icon covering the card, blurred */
  float *acc = (float *)zalloc(sizeof(float) * (size_t)W * H * 3);
  for (int y = 0; y < H; ++y)
    for (int x = 0; x < W; ++x) {
      float c[4];
      const float sx = (float)x / W * (float)w, sy = ((float)y + (W - H) * 0.5f) / W * (float)h;
      sample_bilinear(icon, w, h, sx, sy, c);
      for (int k = 0; k < 3; ++k) acc[(y * W + x) * 3 + k] = c[k];
    }
  float *tmp = (float *)zalloc(sizeof(float) * (size_t)W * H * 3);
  const int rad = 18;
  for (int pass = 0; pass < 3; ++pass) {
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x)
        for (int k = 0; k < 3; ++k) {
          float s = 0;
          int cnt = 0;
          for (int d = -rad; d <= rad; ++d) {
            const int xx = x + d;
            if (xx < 0 || xx >= W) continue;
            s += acc[(y * W + xx) * 3 + k];
            cnt++;
          }
          tmp[(y * W + x) * 3 + k] = s / (float)cnt;
        }
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x)
        for (int k = 0; k < 3; ++k) {
          float s = 0;
          int cnt = 0;
          for (int d = -rad; d <= rad; ++d) {
            const int yy = y + d;
            if (yy < 0 || yy >= H) continue;
            s += tmp[(yy * W + x) * 3 + k];
            cnt++;
          }
          acc[(y * W + x) * 3 + k] = s / (float)cnt;
        }
  }
  for (int i = 0; i < W * H; ++i) {
    for (int k = 0; k < 3; ++k) {
      float v = acc[i * 3 + k] * 0.72f;
      bg[i * 4 + k] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    bg[i * 4 + 3] = 255;
  }
  /* foreground: the icon, scaled */
  const int ox = (W - S) / 2, oy = (H - S) / 2;
  for (int y = 0; y < S; ++y)
    for (int x = 0; x < S; ++x) {
      float c[4];
      sample_bilinear(icon, w, h, ((float)x + 0.5f) / S * (float)w - 0.5f, ((float)y + 0.5f) / S * (float)h - 0.5f, c);
      const float a = c[3] / 255.f;
      uint8_t *p = bg + ((size_t)(oy + y) * W + (size_t)(ox + x)) * 4;
      for (int k = 0; k < 3; ++k) p[k] = (uint8_t)(c[k] * a + p[k] * (1 - a) + 0.5f);
    }
  FILE *f = fopen(path, "wb");
  bool ok = false;
  if (f) {
    ok = stbi_write_png_to_func(png_out, f, W, H, 4, bg, W * 4) != 0;
    fclose(f);
  }
  free(tmp);
  free(acc);
  free(bg);
  stbi_image_free(icon);
  return ok;
}

/* ============================================================================================
 * bike assets
 * ============================================================================================ */

/* A level pack's card on the game's world screen, such as "world_01_default.webp". */
static bool is_pack_card(const char *base) {
  const size_t len = strlen(base);
  return strcmp(base, "christmas_level_card_default.webp") == 0 ||
         (strncmp(base, "world_", 6) == 0 && len > 13 && strcmp(base + len - 13, "_default.webp") == 0);
}

/* The Phase Bike's art, from an APK that has it (Bike Race Deluxe), into offline_assets/ with the other
 * ability bikes' art. True when it was there. */
static bool import_phase_art(zip *zips, int zn, const char *out_dir) {
  static const char *const names[] = {"phase_body.png", "phase_wheel.png"};
  char dir[1100];
  snprintf(dir, sizeof dir, "%s/offline_assets", out_dir);
  int written = 0;
  for (size_t k = 0; k < sizeof names / sizeof names[0]; ++k) {
    char path[1200];
    snprintf(path, sizeof path, "assets/max/%s", names[k]);
    for (int z = 0; z < zn; ++z) {
      const zip_entry *e = zip_find(&zips[z], path);
      size_t size = 0;
      uint8_t *data = e ? zip_read(&zips[z], e, &size) : NULL;
      if (!data) continue;
      int w = 0, h = 0, c = 0;
      if (stbi_info_from_memory(data, (int)size, &w, &h, &c)) {
        br_mkdir(out_dir);
        br_mkdir(dir);
        snprintf(path, sizeof path, "%.1100s/%s", dir, names[k]);
        FILE *f = fopen(path, "wb");
        if (f) {
          const bool wrote = fwrite(data, 1, size, f) == size;
          if (fclose(f) == 0 && wrote) ++written;
        }
      }
      free(data);
      break;
    }
  }
  return written == (int)(sizeof names / sizeof names[0]);
}

static int import_bike_assets(zip *zips, int zn, const char *out_dir, const br_import_options *opt, char *error, size_t error_size) {
  /* This function extracts bike assets from the APK files */
  char dir[1100];
  snprintf(dir, sizeof dir, "%s/bike_assets", out_dir);
  br_mkdir(out_dir);
  br_mkdir(dir);
  
  /* Bike Race stores each complete bike-and-rider drawing as mNN.webp.  They
   * are nodpi assets, so there is no density choice to make. */
  typedef struct {
    char name[64];
    size_t size;
    uint8_t *data;
  } bike_asset;
  
  bike_asset assets[512];
  int asset_count = 0;
  
  /* Scan APK zip archives for bike-related resources */
  for (int z = 0; z < zn; ++z) {
    if (opt && opt->progress) opt->progress(opt->user, 0.98f, "Bike assets");
    
    /* Pick up the numbered full-bike sprites from the user's APK. */
    for (int i = 0; i < zips[z].count; ++i) {
      const char *name = zips[z].e[i].name;
      
      if (strncmp(name, "res/drawable", 12) == 0) {
        const char *base = strrchr(name, '/');
        if (base) base++;  /* Move past the '/' */
        else base = name;

        /* The drawable IDs used by the game resolve to m00.webp, m01.webp,
         * etc.  Restrict the basename so unrelated resources are not copied. */
        const bool numbered_body = base[0] == 'm' && base[1] >= '0' && base[1] <= '9' && base[2] >= '0' && base[2] <= '9' &&
                                   (strcmp(base + 3, ".webp") == 0 ||
                                    /* the bike's other styles (8.34.2): m13_skin1.webp */
                                    (strncmp(base + 3, "_skin", 5) == 0 && base[8] >= '1' && base[8] <= '9' && strcmp(base + 9, ".webp") == 0));
        const bool wheel_asset = strcmp(base, "santa_wheel.webp") == 0 || strcmp(base, "black_friday_wheel.webp") == 0 ||
                                 strcmp(base, "doorbuster_wheel.webp") == 0 || strcmp(base, "black_thunder_wheel.webp") == 0;
        const size_t base_len = strlen(base);
        const bool webp_file = base_len >= 5 && strcmp(base + base_len - 5, ".webp") == 0;
        const bool world_atlas = strncmp(base, "bikerace_textura", 16) == 0 && webp_file;
        const bool track_texture = strncmp(base, "texture_", 8) == 0 && webp_file;
        const bool world_ground = strncmp(base, "pista_mundo", 11) == 0 && webp_file;
        if (is_pack_card(base)) {
          /* One copy per screen density, in base.apk and the split APKs: keep the most detailed (largest). */
          int at = 0;
          while (at < asset_count && strcmp(assets[at].name, base) != 0) ++at;
          size_t size;
          uint8_t *data = at < 512 ? zip_read(&zips[z], &zips[z].e[i], &size) : NULL;
          if (data && at < asset_count && size <= assets[at].size) {
            free(data);
          } else if (data) {
            if (at < asset_count) free(assets[at].data);
            else asset_count++;
            snprintf(assets[at].name, sizeof(assets[at].name), "%s", base);
            assets[at].size = size;
            assets[at].data = data;
          }
        } else if (asset_count < 512 && (numbered_body || wheel_asset || world_atlas || track_texture || world_ground)) {
            /* Extract the file */
            size_t size;
            uint8_t *data = zip_read(&zips[z], &zips[z].e[i], &size);
            if (data) {
              /* Store the asset */
              snprintf(assets[asset_count].name, sizeof(assets[asset_count].name), "%s", base);
              assets[asset_count].size = size;
              assets[asset_count].data = data;
              asset_count++;
            }
          }
        }
      }
  }
  
  /* Write each asset once.  Split APKs may repeat the same resource. */
  for (int i = 0; i < asset_count; ++i) {
    const char *asset_name = assets[i].name;
    int best_index = i;
    
    /* Keep the last copy if a split APK repeats the resource. */
    for (int j = i + 1; j < asset_count; ++j) {
      if (strcmp(assets[j].name, asset_name) == 0) {
        best_index = j;
      }
    }
    
    /* Only write the chosen copy. */
    if (best_index == i) {
      char out_path[1200];
      snprintf(out_path, sizeof out_path, "%.1100s/%.63s", dir, asset_name);
      
      /* Write the file */
      FILE *f = fopen(out_path, "wb");
      if (f) {
        fwrite(assets[i].data, 1, assets[i].size, f);
        fclose(f);
      }
    }
    
    /* Free the data for all entries (we only keep the best ones) */
    free(assets[i].data);
  }
  
  return 0;
}

/* ============================================================================================
 * resources.arsc: resource id -> file path
 * ============================================================================================ */

/* The game names its drawables by resource id, and a shrunk APK renames the files, so the only
 * way from an id to a file is the resource table. Enough of it is read here to resolve file
 * resources (a string value holding the path) for the package's own ids. */
typedef struct arsc {
  const uint8_t *d;
  size_t size;
  const uint8_t *pool; /* global string pool chunk */
} arsc;

static bool arsc_string(const arsc *a, uint32_t index, char *out, size_t out_size) {
  if (!a->pool || !out_size) return false;
  const uint8_t *p = a->pool;
  const uint32_t hsize = rd16(p + 2), csize = rd32(p + 4), count = rd32(p + 8), flags = rd32(p + 16), start = rd32(p + 20);
  if (index >= count || (size_t)(p - a->d) + csize > a->size || hsize + 4ull * count > csize) return false;
  const uint32_t off = rd32(p + hsize + 4 * index);
  if ((size_t)start + off >= csize) return false;
  const uint8_t *s = p + start + off, *end = p + csize;
  size_t n = 0;
  if (flags & 0x100) { /* UTF-8: char count, then byte count, each 1 or 2 bytes */
    s += (s[0] & 0x80) ? 2 : 1;
    if (s >= end) return false;
    if (s[0] & 0x80) {
      n = ((size_t)(s[0] & 0x7f) << 8) | s[1];
      s += 2;
    } else n = *s++;
    if (s + n > end) return false;
    if (n >= out_size) n = out_size - 1;
    memcpy(out, s, n);
  } else { /* UTF-16 */
    size_t len = rd16(s);
    s += 2;
    if (len & 0x8000) {
      len = ((len & 0x7fff) << 16) | rd16(s);
      s += 2;
    }
    for (size_t i = 0; i < len && n + 1 < out_size && s + 2 * i + 1 < end; ++i) {
      const uint16_t c = rd16(s + 2 * i);
      out[n++] = c < 0x80 ? (char)c : '_';
    }
  }
  out[n] = 0;
  return true;
}

static bool arsc_open(arsc *a, const uint8_t *d, size_t size) {
  memset(a, 0, sizeof *a);
  if (size < 12 || rd16(d) != 0x0002) return false;
  a->d = d;
  a->size = size;
  const uint8_t *p = d + rd16(d + 2);
  if ((size_t)(p - d) + 8 <= size && rd16(p) == 0x0001) a->pool = p;
  return a->pool != NULL;
}

/* The string value of resource `id` (a file path for a drawable, the text for a string): the
 * default configuration's (no language), else the first configuration that has one. */
static bool arsc_file(const arsc *a, uint32_t id, char *out, size_t out_size) {
  const uint32_t want_pkg = id >> 24, want_type = (id >> 16) & 0xff, want_entry = id & 0xffff;
  bool found = false;
  const uint8_t *end = a->d + a->size;
  for (const uint8_t *pkg = a->d + rd16(a->d + 2); pkg + 8 <= end;) {
    const uint32_t pkg_size = rd32(pkg + 4);
    if (pkg_size < 8 || pkg + pkg_size > end) break;
    if (rd16(pkg) == 0x0200 && rd32(pkg + 8) == want_pkg) {
      const uint8_t *pend = pkg + pkg_size;
      for (const uint8_t *c = pkg + rd16(pkg + 2); c + 8 <= pend;) {
        const uint32_t csize = rd32(c + 4);
        if (csize < 8 || c + csize > pend) break;
        if (rd16(c) == 0x0201 && c[8] == want_type) {
          const uint32_t hsize = rd16(c + 2), flags = c[9], count = rd32(c + 12), entries = rd32(c + 16);
          uint32_t off = 0xffffffffu;
          if (flags & 0x01) { /* sparse: (entry index, offset / 4) pairs */
            for (uint32_t i = 0; i < count && hsize + 4 * i + 4 <= csize; ++i)
              if (rd16(c + hsize + 4 * i) == want_entry) {
                off = 4u * rd16(c + hsize + 4 * i + 2);
                break;
              }
          } else if (want_entry < count) {
            if (flags & 0x02) { /* 16-bit offsets, in units of 4 */
              const uint16_t o = rd16(c + hsize + 2 * want_entry);
              if (o != 0xffff) off = 4u * o;
            } else off = rd32(c + hsize + 4 * want_entry);
          }
          if (off != 0xffffffffu && (size_t)entries + off + 8 <= csize) {
            const uint8_t *e = c + entries + off;
            const uint16_t eflags = rd16(e + 2);
            uint8_t type = 0;
            uint32_t data = 0;
            if (eflags & 0x08) { /* compact entry: value type in the flags' high byte, data inline */
              type = (uint8_t)(eflags >> 8);
              data = rd32(e + 4);
            } else if (!(eflags & 0x01) && (size_t)entries + off + 16 <= csize) {
              const uint8_t *v = e + rd16(e);
              type = v[3];
              data = rd32(v + 4);
            }
            /* the configuration follows the 20-byte header: size, imsi, then language[2] */
            const bool default_lang = hsize >= 32 && c[28] == 0 && c[29] == 0;
            if (type == 0x03 && (default_lang || !found)) {
              char text[512];
              if (arsc_string(a, data, text, sizeof text)) {
                snprintf(out, out_size, "%s", text);
                found = true;
                if (default_lang) return true;
              }
            }
          }
        }
        c += csize;
      }
    }
    pkg += pkg_size;
  }
  return found;
}

static const arsc *g_res; /* the resource table of the APK being scanned, for res_string */

static bool res_string(uint32_t id, char *out, size_t size) {
  out[0] = 0;
  return g_res && arsc_file(g_res, id, out, size);
}

/* ============================================================================================
 * bikes: the game's own bike code, found by its shape
 * ============================================================================================ */

/* The bike code is found by shape rather than by its obfuscated names, so any version of the
 * game (and any mod of it) works:
 *   - the bike class is the one whose constructor takes (type enum, 5 floats, position, 2 floats,
 *     gravity, 2 booleans), the same in every version seen (7.x and 8.x);
 *   - which field holds which constructor argument is learned by building one bike with marker
 *     values through that constructor (and its longer variants: reverse, all-wheel, extra chance);
 *   - the factory is the static (type, position) -> bike method that gives the most distinct bikes
 *     over all types (others with that shape build plain festival bikes);
 *   - festival bikes are built through the class that turns a festival description into a bike,
 *     with the powers the bike class keeps per type;
 *   - the render tables are the static maps keyed by bike type in classes whose static
 *     initializer reads the type enum: Float (body scale), position (body offset), RectF (body
 *     crop), Integer (drawable ids: the body art, and the bikes' own wheel art). */

typedef struct bike_rec {
  int32_t type;
  char id[64], name[96];
  float top, power, brake, lean, torque, front_x, rear_x, grav_x, grav_y;
  int32_t unbreakable, body, reverse, all_wheel, extra;
  float scale, off_x, off_y, crop_w, crop_h;
  char sprite[256], wheel[256]; /* resource paths in the APK, "" for none */
} bike_rec;

typedef struct bike_scan {
  cls *bike, *type, *vec;
  method *ctor, *factories[8];
  int factory_n, ctor_extra; /* constructor arguments after the two booleans: 0..3 */
  /* field names, learned from the marker bike */
  const char *f_top, *f_power, *f_brake, *f_lean, *f_torque, *f_front, *f_rear, *f_grav, *f_type;
  const char *f_unb, *f_body, *f_rev, *f_awd, *f_extra;
  obj *powers;
  cls *fest;
  method *fest_init, *fest_build;
  obj *scale_map, *offset_map, *crop_map, *body_res, *wheel_res;
  method *name_m; /* the type's in-game name: an instance (Context) -> String method */
  obj *fest_table;         /* the built-in festival bikes: type -> description */
  const char *f_fest_name; /* the description's name field */
} bike_scan;

static void str_utf8(const obj *s, char *out, size_t size);

/* BR_BIKE_TRACE=1 logs what the bike scan found and what failed. */
static bool bike_trace(void) {
  static int on = -1;
  if (on < 0) on = getenv("BR_BIKE_TRACE") != NULL;
  return on != 0;
}

static bool bike_call(method *m, slot *a, int n, slot *r) {
  r->j = 0;
  if (!m) return false;
  V->exc = NULL;
  g_err[0] = 0;
  V->budget = 5000000ull;
  /* building a bike takes a few KB; anything far beyond that is not the code we want */
  g_alloc_limit = g_alloc_total + ((size_t)32 << 20);
  const bool ok = run(m, a, n, r) == 0;
  g_alloc_limit = BR_ALLOC_CAP;
  return ok;
}

/* The parameter type descriptors of a method id, up to `max`; returns the count. */
static int proto_params(const dex *x, uint32_t proto, const char **out, int max) {
  const uint32_t off = proto_list(x, proto);
  if (!off) return 0;
  const uint32_t n = rd32(x->d + off);
  for (uint32_t i = 0; i < n && (int)i < max; ++i) out[i] = dex_type(x, rd16(x->d + off + 4 + 2 * i));
  return (int)n;
}

/* A float field pair of a position object: its first two float fields, in declaration order. */
static void vec_read(obj *v, float *x, float *y) {
  *x = *y = 0.f;
  if (!v || !v->f) return;
  int got = 0;
  for (cls *c = v->c; c && got < 2; c = c->super) {
    for (int i = 0; i < c->inf_n && got < 2; ++i) {
      if (strcmp(c->inf[i].type, "F") != 0) continue;
      if (got++ == 0) *x = v->f[c->inf[i].index].f;
      else *y = v->f[c->inf[i].index].f;
    }
  }
}

static obj *new_vec(bike_scan *s) {
  obj *v = new_obj(s->vec);
  method *init = method_by_name(s->vec, "<init>", "()V");
  slot a[1], r;
  a[0].l = v;
  if (init) bike_call(init, a, 1, &r);
  return v;
}

/* Finds the bike class by its constructor's shape. */
static bool find_bike_class(bike_scan *s) {
  for (int d = 0; d < V->dex_n; ++d) {
    const dex *x = &V->dexes[d];
    for (uint32_t i = 0; i < x->meth_n; ++i) {
      const uint8_t *m = x->d + x->meth_off + i * 8;
      if (strcmp(dex_str(x, rd32(m + 4)), "<init>") != 0) continue;
      const uint32_t proto = rd16(m + 2);
      if (strcmp(proto_shorty(x, proto), "VLFFFFFLFFLZZ") != 0) continue;
      const char *p[12];
      if (proto_params(x, proto, p, 12) != 12 || strcmp(p[6], p[9]) != 0) continue;
      cls *bike = find_class(dex_type(x, rd16(m)));
      cls *type = find_class(p[0]);
      if (bike->native || type->native || type->kind != K_ENUM) continue;
      s->bike = bike;
      s->type = type;
      s->vec = find_class(p[6]);
      return !s->vec->native;
    }
  }
  return false;
}

static const char *field_with(obj *o, const char *type, bool (*match)(const slot *, const void *), const void *want) {
  for (cls *c = o->c; c; c = c->super)
    for (int i = 0; i < c->inf_n; ++i)
      if (strcmp(c->inf[i].type, type) == 0 && match(&o->f[c->inf[i].index], want)) return c->inf[i].name;
  return NULL;
}
static bool match_float(const slot *s, const void *w) { return s->f == *(const float *)w; }
static bool match_int(const slot *s, const void *w) { return s->i == *(const int32_t *)w; }
static bool match_ref(const slot *s, const void *w) { return s->l == (const obj *)w; }

/* Builds marker bikes through the longest constructor to learn the field of each argument. */
static bool learn_fields(bike_scan *s, obj *some_type) {
  /* the constructor variants: (..ZZ), (..ZZZ), (..ZZZZ), (..ZZZZI) */
  char base[300];
  snprintf(base, sizeof base, "(%sFFFFF%sFF%sZZ", s->type->desc, s->vec->desc, s->vec->desc);
  static const char *const tails[] = {")V", "Z)V", "ZZ)V", "ZZI)V"};
  for (int k = 3; k >= 0 && !s->ctor; --k) {
    char sig[320];
    snprintf(sig, sizeof sig, "%s%s", base, tails[k]);
    for (int i = 0; i < s->bike->m_n; ++i)
      if (strcmp(s->bike->m[i].name, "<init>") == 0 && strcmp(s->bike->m[i].sig, sig) == 0 && s->bike->m[i].code) {
        s->ctor = &s->bike->m[i];
        s->ctor_extra = k; /* 1: reverse, 2: + all-wheel, 3: + extra-chance int */
      }
  }
  if (!s->ctor) return false;
  const int nbool = 2 + (s->ctor_extra >= 2 ? 2 : s->ctor_extra);
  const bool has_int = s->ctor_extra == 3;
  /* three marker bikes; each boolean argument gets its own on/off pattern over them */
  static const int pattern[4][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 0}};
  obj *bikes[3];
  obj *grav[3];
  for (int run_i = 0; run_i < 3; ++run_i) {
    slot a[16], r;
    int n = 0;
    obj *b = new_obj(s->bike);
    a[n++].l = b;
    a[n++].l = some_type;
    for (int k = 0; k < 5; ++k) {
      SETF(a[n], 101.25f + (float)k);
      n++;
    }
    a[n++].l = new_vec(s);
    SETF(a[n], 106.25f);
    n++;
    SETF(a[n], 107.25f);
    n++;
    grav[run_i] = new_vec(s);
    a[n++].l = grav[run_i];
    for (int k = 0; k < nbool; ++k) {
      SETI(a[n], pattern[k][run_i]);
      n++;
    }
    if (has_int) {
      SETI(a[n], 7700 + run_i);
      n++;
    }
    if (!bike_call(s->ctor, a, n, &r)) return false;
    bikes[run_i] = b;
  }
  const char **ff[7] = {&s->f_top, &s->f_power, &s->f_brake, &s->f_lean, &s->f_torque, &s->f_front, &s->f_rear};
  for (int k = 0; k < 7; ++k) {
    const float want = k < 5 ? 101.25f + (float)k : (k == 5 ? 106.25f : 107.25f);
    *ff[k] = field_with(bikes[0], "F", match_float, &want);
    if (!*ff[k]) return false;
  }
  s->f_grav = field_with(bikes[0], s->vec->desc, match_ref, grav[0]);
  s->f_type = field_with(bikes[0], s->type->desc, match_ref, some_type);
  if (!s->f_grav || !s->f_type) return false;
  const char **fb[4] = {&s->f_unb, &s->f_body, &s->f_rev, &s->f_awd};
  for (int k = 0; k < nbool; ++k) {
    /* the boolean field whose value follows this argument's pattern in all three bikes */
    for (cls *c = s->bike; c && !*fb[k]; c = c->super)
      for (int i = 0; i < c->inf_n && !*fb[k]; ++i) {
        if (strcmp(c->inf[i].type, "Z") != 0) continue;
        const int idx = c->inf[i].index;
        bool same = true;
        for (int r = 0; r < 3; ++r) same = same && (bikes[r]->f[idx].i != 0) == (pattern[k][r] != 0);
        if (same) *fb[k] = c->inf[i].name;
      }
  }
  if (has_int) {
    const int32_t want = 7700;
    s->f_extra = field_with(bikes[0], "I", match_int, &want);
  }
  return s->f_unb && s->f_body;
}

static float rec_float(obj *o, const char *f, float fallback) {
  slot *s = f ? obj_field(o, f) : NULL;
  return s ? s->f : fallback;
}
static int32_t rec_int(obj *o, const char *f) {
  slot *s = f ? obj_field(o, f) : NULL;
  return s ? s->i : 0;
}

static obj *map_value(obj *map, obj *key) {
  if (!map) return NULL;
  const int i = map_find(map, key);
  return i >= 0 ? map->p.map.v[i] : NULL;
}

/* Builds a bike through a static (type, position) method; NULL if it throws or builds another type. */
static obj *build_with(bike_scan *s, method *m, obj *type) {
  slot a[2], r;
  a[0].l = type;
  a[1].l = new_vec(s);
  if (!bike_call(m, a, 2, &r) || !r.l || r.l->c != s->bike) {
    if (bike_trace()) {
      char e[200];
      describe_exc(e, sizeof e);
      fprintf(stderr, "bikes: %s.%s threw: %s %s\n", m->owner->desc, m->name, e, g_err);
    }
    return NULL;
  }
  slot *t = obj_field(r.l, s->f_type);
  return t && t->l == type ? r.l : NULL; /* a placeholder type falls back to another bike */
}

/* The festival description class: a class (not the bike's) with a no-argument method returning a
 * bike and a constructor taking the type enum and an array of the powers' element type. */
static void find_fest(bike_scan *s, obj *some_powers) {
  if (!some_powers || some_powers->kind != K_ARRAY) return;
  const char *arr = some_powers->c->desc; /* "[L...;" */
  char want_ret[300];
  snprintf(want_ret, sizeof want_ret, ")%s", s->bike->desc);
  for (int d = 0; d < V->dex_n && !s->fest; ++d) {
    const dex *x = &V->dexes[d];
    for (uint32_t i = 0; i < x->meth_n && !s->fest; ++i) {
      const uint8_t *m = x->d + x->meth_off + i * 8;
      const uint32_t proto = rd16(m + 2);
      const char *ret = proto_ret(x, proto);
      if (strcmp(ret, s->bike->desc) != 0 || proto_list(x, proto) != 0) continue;
      const char *owner = dex_type(x, rd16(m));
      if (strcmp(owner, s->bike->desc) == 0) continue;
      cls *c = find_class(owner);
      if (c->native) continue;
      method *build = NULL, *init = NULL;
      for (int k = 0; k < c->m_n; ++k) {
        method *mm = &c->m[k];
        if (!mm->code) continue;
        if (strcmp(mm->name, dex_str(x, rd32(m + 4))) == 0 && strncmp(mm->sig, "()", 2) == 0 && !(mm->access & 0x8)) build = mm;
        if (strcmp(mm->name, "<init>") == 0 && strstr(mm->sig, s->type->desc) && strstr(mm->sig, arr)) init = mm;
      }
      if (build && init) {
        s->fest = c;
        s->fest_build = build;
        s->fest_init = init;
      }
    }
  }
}

/* The game's built-in festival bikes: a static no-argument method returning a map from bike type to
 * festival description (found by a raw scan for a method creating descriptions), with each
 * description's name (its string field). The game uses these when no festival is downloaded. */
static void find_fest_table(bike_scan *s) {
  if (!s->fest) return;
  for (int d = 0; d < V->dex_n && !s->fest_table; ++d) {
    const dex *x = &V->dexes[d];
    for (uint32_t i = 0; i < x->meth_n && !s->fest_table; ++i) {
      const uint8_t *mid = x->d + x->meth_off + i * 8;
      const uint32_t proto = rd16(mid + 2);
      if (proto >= x->proto_n || rd32(x->d + x->proto_off + proto * 12 + 8) != 0) continue; /* no parameters */
      const char *ret = proto_ret(x, proto);
      if (strncmp(ret, "Ljava/util/", 11) != 0 || !strstr(ret, "Map;")) continue;
      cls *c = find_class(dex_type(x, rd16(mid)));
      if (c->native) continue;
      method *m = NULL;
      for (int k = 0; k < c->m_n && !m; ++k)
        if (strcmp(c->m[k].name, dex_str(x, rd32(mid + 4))) == 0 && (c->m[k].access & 0x8) && c->m[k].code &&
            strncmp(c->m[k].sig, "()", 2) == 0)
          m = &c->m[k];
      if (!m || m->x != x) continue;
      /* does it create festival descriptions? (new-instance of the description class) */
      const uint32_t units = rd32(m->code + 12);
      const uint8_t *ins = m->code + 16;
      bool creates = false;
      for (uint32_t u = 0; u + 1 < units && !creates; ++u)
        if (ins[2 * u] == 0x22 && rd16(ins + 2 * (u + 1)) < x->type_n && strcmp(dex_type(x, rd16(ins + 2 * (u + 1))), s->fest->desc) == 0)
          creates = true;
      if (!creates) continue;
      slot r;
      if (!bike_call(m, NULL, 0, &r) || !r.l || r.l->kind != K_MAP || !r.l->p.map.n) continue;
      if (!r.l->p.map.v[0] || r.l->p.map.v[0]->c != s->fest) continue;
      s->fest_table = r.l;
    }
  }
  if (!s->fest_table) return;
  /* the name: the description's string field that holds a value */
  obj *d0 = s->fest_table->p.map.v[0];
  for (cls *c = s->fest; c && !s->f_fest_name; c = c->super)
    for (int i = 0; i < c->inf_n && !s->f_fest_name; ++i)
      if (strcmp(c->inf[i].type, "Ljava/lang/String;") == 0 && d0->f[c->inf[i].index].l) s->f_fest_name = c->inf[i].name;
}

/* A festival bike from the game's built-in table: its description's own bike. */
static obj *build_fest_table(bike_scan *s, obj *type) {
  obj *desc = map_value(s->fest_table, type);
  if (!desc || desc->c != s->fest) return NULL;
  slot a[1], r;
  a[0].l = desc;
  if (!bike_call(s->fest_build, a, 1, &r) || !r.l || r.l->c != s->bike) return NULL;
  return r.l;
}

/* The built-in festival name of a type, or "". */
static void fest_table_name(bike_scan *s, obj *type, char *out, size_t size) {
  out[0] = 0;
  obj *desc = map_value(s->fest_table, type);
  slot *f = desc && s->f_fest_name ? obj_field(desc, s->f_fest_name) : NULL;
  if (f && f->l) str_utf8(f->l, out, size);
}

/* Builds a festival bike: its description with the type's powers, then the description's bike. */
static obj *build_fest(bike_scan *s, obj *type) {
  obj *p = map_value(s->powers, type);
  if (!s->fest || !p) return NULL;
  slot a[16], r;
  int n = 0;
  obj *desc = new_obj(s->fest);
  a[n++].l = desc;
  /* fill the constructor's parameters by type: the bike type, the powers, defaults elsewhere */
  const char *sig = s->fest_init->sig + 1;
  while (*sig && *sig != ')' && n < 16) {
    const char *t = sig;
    while (*sig == '[') ++sig;
    if (*sig == 'L') sig = strchr(sig, ';') + 1;
    else ++sig;
    const size_t len = (size_t)(sig - t);
    a[n].j = 0;
    if (len == strlen(s->type->desc) && strncmp(t, s->type->desc, len) == 0) a[n].l = type;
    else if (len == strlen(p->c->desc) && strncmp(t, p->c->desc, len) == 0) a[n].l = p;
    else if (strncmp(t, "Ljava/lang/String;", len) == 0) a[n].l = new_string_c("");
    else if (t[0] == '[' && t[1] != '[' && t[1] != 'L') {
      char d[3] = {'[', t[1], 0};
      a[n].l = new_array(d, 0);
    }
    if (t[0] == 'J' || t[0] == 'D') return NULL; /* wide arguments: not this shape */
    n++;
  }
  if (!bike_call(s->fest_init, a, n, &r)) return NULL;
  a[0].l = desc;
  if (!bike_call(s->fest_build, a, 1, &r) || !r.l || r.l->c != s->bike) return NULL;
  return r.l;
}

/* Classes whose static initializer reads a static field of the type enum (by a raw scan of its
 * code for sget-object): where the per-type render tables live. */
static int render_table_classes(bike_scan *s, cls **out, int max) {
  int n = 0;
  for (int d = 0; d < V->dex_n && n < max; ++d) {
    const dex *x = &V->dexes[d];
    for (uint32_t c = 0; c < x->cls_n && n < max; ++c) {
      const uint8_t *cd = x->d + x->cls_off + c * 32;
      const uint32_t data_off = rd32(cd + 24);
      if (!data_off || !dex_has(x, data_off, 1)) continue;
      const uint8_t *p = x->d + data_off;
      const uint32_t sf = uleb(&p), inf = uleb(&p), dm = uleb(&p);
      uleb(&p);
      if (((uint64_t)sf + inf) * 2 + (uint64_t)dm * 3 > x->n - data_off) continue;
      for (uint32_t i = 0; i < sf + inf; ++i) uleb(&p), uleb(&p);
      uint32_t midx = 0;
      bool hit = false;
      for (uint32_t i = 0; i < dm && !hit; ++i) {
        midx += uleb(&p);
        const uint32_t access = uleb(&p), code_off = uleb(&p);
        if (!(access & 0x10000) || !(access & 0x8) || !dex_code_ok(x, code_off)) continue; /* static constructor */
        const uint8_t *code = x->d + code_off;
        const uint32_t units = rd32(code + 12);
        const uint8_t *ins = code + 16;
        for (uint32_t u = 0; u + 1 < units && !hit; ++u) {
          if (ins[2 * u] != 0x62) continue; /* sget-object vAA, field@BBBB */
          const uint32_t fidx = rd16(ins + 2 * (u + 1));
          if (fidx < x->field_n && strcmp(dex_type(x, rd16(x->d + x->field_off + fidx * 8)), s->type->desc) == 0) hit = true;
        }
      }
      (void)midx;
      if (!hit) continue;
      cls *k = find_class(dex_type(x, rd32(cd)));
      if (!k->native && k != s->type && k != s->bike) out[n++] = k;
    }
  }
  return n;
}

static bool is_res_image(const arsc *res, obj *id_box, char *path, size_t size) {
  if (!res || !id_box || id_box->kind != K_BOX || !arsc_file(res, id_box->p.box.v.u, path, size)) return false;
  const size_t n = strlen(path);
  return n > 5 && (strcmp(path + n - 5, ".webp") == 0 || strcmp(path + n - 4, ".png") == 0);
}

/* Picks the render tables out of the classes' static maps keyed by the bike type. */
static void find_render_tables(bike_scan *s, const arsc *res) {
  cls *cands[64];
  const int cn = render_table_classes(s, cands, 64);
  int best_scale = 0, best_off = 0, best_crop = 0, best_body = 0, best_wheel = 0;
  char path[512];
  for (int i = 0; i < cn; ++i) {
    cls *c = cands[i];
    V->exc = NULL;
    V->budget = 5000000ull;
    /* render tables take little memory; a class that allocates much more (a screen, a cache) is
     * not one, and is stopped */
    g_alloc_limit = g_alloc_total + ((size_t)32 << 20);
    const int failed = init_class(c);
    g_alloc_limit = BR_ALLOC_CAP;
    if (failed) continue;
    for (int f = 0; f < c->sf_n; ++f) {
      obj *m = c->sf[f].value.l;
      if (strcmp(c->sf[f].type, "Ljava/util/Map;") != 0 || !m || m->kind != K_MAP || m->p.map.n == 0) continue;
      obj *k0 = m->p.map.k[0], *v0 = m->p.map.v[0];
      if (!k0 || k0->c != s->type || !v0) continue;
      const int n = m->p.map.n;
      if (v0->kind == K_BOX && v0->p.box.t == 'F') {
        if (n > best_scale) best_scale = n, s->scale_map = m;
      } else if (v0->c == s->vec) {
        if (n > best_off) best_off = n, s->offset_map = m;
      } else if (strcmp(v0->c->desc, "Landroid/graphics/RectF;") == 0) {
        if (n > best_crop) best_crop = n, s->crop_map = m;
      } else if (v0->kind == K_BOX && v0->p.box.t == 'I') {
        /* drawable ids: the body art covers most types; wheel art is named as such */
        int images = 0, wheels = 0;
        for (int e = 0; e < n; ++e)
          if (is_res_image(res, m->p.map.v[e], path, sizeof path)) {
            images++;
            const char *b = strrchr(path, '/');
            if (strstr(b ? b : path, "wheel")) wheels++;
          }
        if (wheels > 0 && wheels * 2 >= images) {
          if (wheels > best_wheel) best_wheel = wheels, s->wheel_res = m;
        } else if (images > best_body) best_body = images, s->body_res = m;
      }
    }
  }
}

static void res_path(const arsc *res, obj *id_box, char *out, size_t size) {
  out[0] = 0;
  if (!is_res_image(res, id_box, out, size)) out[0] = 0;
}

/* "SANTA_HOG" -> "Santa Hog", "WORLDCUP_USA" -> "World Cup USA". */
static void bike_display_name(const char *e, char *out, size_t size) {
  size_t n = 0;
  if (strncmp(e, "WORLDCUP_", 9) == 0) {
    n = (size_t)snprintf(out, size, "World Cup ");
    e += 9;
  }
  while (*e && n + 1 < size) {
    const char *w = e;
    while (*e && *e != '_') ++e;
    const size_t len = (size_t)(e - w);
    const bool caps = len == 3 && strncmp(w, "USA", 3) == 0;
    for (size_t i = 0; i < len && n + 1 < size; ++i)
      out[n++] = (char)(i == 0 || caps ? w[i] : (w[i] >= 'A' && w[i] <= 'Z' ? w[i] + 32 : w[i]));
    if (*e == '_') {
      ++e;
      if (n + 1 < size) out[n++] = ' ';
    }
  }
  out[n] = 0;
}

/* A Java string as UTF-8. */
static void str_utf8(const obj *s, char *out, size_t size) {
  size_t n = 0;
  for (int32_t i = 0; s && s->kind == K_STRING && i < s->p.str.n; ++i) {
    const uint16_t c = s->p.str.s[i];
    char b[4];
    size_t k;
    if (c >= 0xd800 && c < 0xdc00 && i + 1 < s->p.str.n && s->p.str.s[i + 1] >= 0xdc00 && s->p.str.s[i + 1] < 0xe000) {
      const uint32_t cp = 0x10000 + (((uint32_t)c - 0xd800) << 10) + (s->p.str.s[++i] - 0xdc00); /* surrogate pair */
      b[0] = (char)(0xf0 | (cp >> 18)), b[1] = (char)(0x80 | ((cp >> 12) & 0x3f)), b[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
      b[3] = (char)(0x80 | (cp & 0x3f)), k = 4;
    } else if (c < 0x80) b[0] = (char)c, k = 1;
    else if (c < 0x800) b[0] = (char)(0xc0 | (c >> 6)), b[1] = (char)(0x80 | (c & 0x3f)), k = 2;
    else b[0] = (char)(0xe0 | (c >> 12)), b[1] = (char)(0x80 | ((c >> 6) & 0x3f)), b[2] = (char)(0x80 | (c & 0x3f)), k = 3;
    if (n + k + 1 > size) break;
    memcpy(out + n, b, k);
    n += k;
  }
  if (size) out[n] = 0;
}

/* The type's name as the game shows it (its name method, reading the APK's strings), tidied to
 * one line; empty when the game has none for it. */
static bool game_bike_name(method *name_m, obj *type, char *out, size_t size) {
  out[0] = 0;
  if (!name_m || !g_res_context) return false;
  slot a[2], r;
  a[0].l = type;
  a[1].l = g_res_context;
  if (!bike_call(name_m, a, 2, &r) || !r.l || r.l->kind != K_STRING) return false;
  char text[256];
  str_utf8(r.l, text, sizeof text);
  size_t n = 0;
  for (const char *p = text; *p && n + 1 < size; ++p) {
    const char c = (*p == '\t' || *p == '\n' || *p == '\r') ? ' ' : *p;
    if (c == ' ' && (n == 0 || out[n - 1] == ' ')) continue;
    out[n++] = c;
  }
  while (n > 0 && out[n - 1] == ' ') --n;
  out[n] = 0;
  return n > 0;
}

/* The type's name method: of its instance (Context) -> String methods, the one giving the most
 * distinct short, name-like strings over all types (the others give product ids or descriptions). */
static method *find_name_method(bike_scan *s, obj **types, int32_t count) {
  method *best = NULL;
  int best_score = 2; /* at least 3 names */
  for (int i = 0; i < s->type->m_n; ++i) {
    method *m = &s->type->m[i];
    if ((m->access & 0x8) || !m->code || strcmp(m->sig, "(Landroid/content/Context;)Ljava/lang/String;") != 0) continue;
    char names[128][40];
    int score = 0;
    for (int32_t t = 0; t < count && t < 128; ++t) {
      char name[96];
      names[t][0] = 0;
      if (!types[t] || !game_bike_name(m, types[t], name, sizeof name)) continue;
      const size_t len = strlen(name);
      if (len > 32 || strchr(name, '.') || strchr(name, '_')) continue; /* product ids, sentences */
      bool dup = false;
      for (int32_t k = 0; k < t && !dup; ++k) dup = strcmp(names[k], name) == 0;
      snprintf(names[t], sizeof names[t], "%s", name);
      score += !dup;
    }
    if (score > best_score) best_score = score, best = m;
  }
  return best;
}

static void fill_rec(bike_scan *s, const arsc *res, obj *type, obj *bike, bike_rec *r) {
  memset(r, 0, sizeof *r);
  r->type = type->p.en.ordinal;
  char enum_name[96];
  str_ascii(type->p.en.name, enum_name, sizeof enum_name);
  /* the name the game shows: its name method, else its festival table, else from the type's name */
  if (!game_bike_name(s->name_m, type, r->name, sizeof r->name)) {
    fest_table_name(s, type, r->name, sizeof r->name);
    if (!r->name[0]) bike_display_name(enum_name, r->name, sizeof r->name);
  }
  for (char *c = enum_name; *c; ++c) *c = (char)(*c >= 'A' && *c <= 'Z' ? *c + 32 : *c);
  snprintf(r->id, sizeof r->id, "%s", enum_name);
  r->top = rec_float(bike, s->f_top, 44.f);
  r->power = rec_float(bike, s->f_power, 16.f);
  r->brake = rec_float(bike, s->f_brake, 12.f);
  r->lean = rec_float(bike, s->f_lean, 1.f);
  r->torque = rec_float(bike, s->f_torque, 2000.f);
  r->front_x = rec_float(bike, s->f_front, 0.17f);
  r->rear_x = rec_float(bike, s->f_rear, -0.2f);
  slot *g = obj_field(bike, s->f_grav);
  r->grav_y = -4.f;
  if (g && g->l) vec_read(g->l, &r->grav_x, &r->grav_y);
  r->unbreakable = rec_int(bike, s->f_unb) != 0;
  r->body = rec_int(bike, s->f_body) != 0;
  r->reverse = rec_int(bike, s->f_rev) != 0;
  r->all_wheel = rec_int(bike, s->f_awd) != 0;
  r->extra = rec_int(bike, s->f_extra);
  obj *sb = map_value(s->scale_map, type), *ob = map_value(s->offset_map, type), *cb = map_value(s->crop_map, type);
  r->scale = sb && sb->kind == K_BOX ? sb->p.box.v.f : 0.53866667f;
  r->off_y = -0.01f;
  if (ob) vec_read(ob, &r->off_x, &r->off_y);
  r->crop_w = cb ? lib_field(cb, "right")->f - lib_field(cb, "left")->f : 0.7890625f;
  r->crop_h = cb ? lib_field(cb, "bottom")->f - lib_field(cb, "top")->f : 0.6640625f;
  res_path(res, map_value(s->body_res, type), r->sprite, sizeof r->sprite);
  res_path(res, map_value(s->wheel_res, type), r->wheel, sizeof r->wheel);
}

static bool rec_same_physics(const bike_rec *a, const bike_rec *b) {
  return a->top == b->top && a->power == b->power && a->brake == b->brake && a->lean == b->lean && a->front_x == b->front_x &&
         a->rear_x == b->rear_x && a->grav_x == b->grav_x && a->grav_y == b->grav_y && a->unbreakable == b->unbreakable &&
         a->body == b->body && a->reverse == b->reverse && a->all_wheel == b->all_wheel && a->extra == b->extra;
}

/* Every bike the APK's code defines, built by that code. Returns the count, or -1 with a reason. */
static int scan_bikes(const arsc *res, bike_rec **out, char *error, size_t error_size) {
  *out = NULL;
  bike_scan s;
  memset(&s, 0, sizeof s);
  if (!find_bike_class(&s)) {
    snprintf(error, error_size, "no bike code found in this APK");
    return -1;
  }
  if (init_class(s.type) || init_class(s.bike)) {
    char e[200];
    describe_exc(e, sizeof e);
    snprintf(error, error_size, "the bike classes did not load: %s%s%s", e, g_err[0] ? "; " : "", g_err);
    return -1;
  }
  /* the types, from values() or the enum's own array */
  char want[300];
  snprintf(want, sizeof want, "()[%s", s.type->desc);
  obj *all = NULL;
  slot r;
  for (int i = 0; i < s.type->m_n && !all; ++i)
    if ((s.type->m[i].access & 0x8) && strcmp(s.type->m[i].sig, want) == 0 && bike_call(&s.type->m[i], NULL, 0, &r) && r.l &&
        r.l->kind == K_ARRAY)
      all = r.l;
  for (int i = 0; i < s.type->sf_n && !all; ++i)
    if (strcmp(s.type->sf[i].type, want + 2) == 0 && s.type->sf[i].value.l && s.type->sf[i].value.l->kind == K_ARRAY) all = s.type->sf[i].value.l;
  if (!all || all->len == 0) {
    snprintf(error, error_size, "the bike types were not found");
    return -1;
  }
  obj **types = (obj **)all->data;
  if (!learn_fields(&s, types[0])) {
    snprintf(error, error_size, "the bike constructor's fields could not be told apart");
    return -1;
  }
  /* the factory candidates: static (type, position) -> bike */
  snprintf(want, sizeof want, "(%s%s)%s", s.type->desc, s.vec->desc, s.bike->desc);
  for (int i = 0; i < s.bike->m_n && s.factory_n < 8; ++i)
    if ((s.bike->m[i].access & 0x8) && s.bike->m[i].code && strcmp(s.bike->m[i].sig, want) == 0) s.factories[s.factory_n++] = &s.bike->m[i];
  if (!s.factory_n) {
    snprintf(error, error_size, "the bike factory was not found");
    return -1;
  }
  /* the powers map: a static map of the bike class from type to an array */
  for (int i = 0; i < s.bike->sf_n && !s.powers; ++i) {
    obj *m = s.bike->sf[i].value.l;
    if (m && m->kind == K_MAP && m->p.map.n && m->p.map.k[0] && m->p.map.k[0]->c == s.type && m->p.map.v[0] &&
        m->p.map.v[0]->kind == K_ARRAY && m->p.map.v[0]->elem == 'L')
      s.powers = m;
  }
  if (s.powers) find_fest(&s, s.powers->p.map.v[0]);
  find_fest_table(&s);
  if (bike_trace())
    fprintf(stderr, "bikes: festival table %d bikes, name field %s\n", s.fest_table ? s.fest_table->p.map.n : 0,
            s.f_fest_name ? s.f_fest_name : "-");
  find_render_tables(&s, res);
  /* the names as the game shows them: its name method, with a Context reading the APK's strings */
  g_res = res;
  g_res_context = new_obj(find_class("Landroid/content/Context;"));
  s.name_m = find_name_method(&s, types, all->len);
  if (bike_trace()) fprintf(stderr, "bikes: name method %s\n", s.name_m ? s.name_m->name : "-");
  if (bike_trace())
    fprintf(stderr,
            "bikes: class %s type %s vec %s ctor+%d factories %d | top %s power %s brake %s lean %s torque %s front %s rear %s grav %s "
            "type %s unb %s body %s rev %s awd %s extra %s | powers %d fest %s | scale %d offset %d crop %d body %d wheel %d\n",
            s.bike->desc, s.type->desc, s.vec->desc, s.ctor_extra, s.factory_n, s.f_top, s.f_power, s.f_brake, s.f_lean, s.f_torque,
            s.f_front, s.f_rear, s.f_grav, s.f_type, s.f_unb, s.f_body, s.f_rev ? s.f_rev : "-", s.f_awd ? s.f_awd : "-",
            s.f_extra ? s.f_extra : "-", s.powers ? s.powers->p.map.n : 0, s.fest ? s.fest->desc : "-",
            s.scale_map ? s.scale_map->p.map.n : 0, s.offset_map ? s.offset_map->p.map.n : 0, s.crop_map ? s.crop_map->p.map.n : 0,
            s.body_res ? s.body_res->p.map.n : 0, s.wheel_res ? s.wheel_res->p.map.n : 0);

  /* the factory: the candidate that builds the most distinct bikes */
  bike_rec *recs = (bike_rec *)zalloc(sizeof(bike_rec) * (size_t)all->len);
  int best = -1, best_distinct = -1;
  for (int f = 0; f < s.factory_n; ++f) {
    int built = 0, distinct = 0;
    for (int32_t t = 0; t < all->len; ++t) {
      obj *b = types[t] ? build_with(&s, s.factories[f], types[t]) : NULL;
      if (!b) continue;
      fill_rec(&s, res, types[t], b, &recs[built]);
      bool seen = false;
      for (int k = 0; k < built && !seen; ++k) seen = rec_same_physics(&recs[k], &recs[built]);
      distinct += !seen;
      built++;
    }
    if (distinct > best_distinct) best_distinct = distinct, best = f;
  }
  /* build: the factory, else the festival description, else another (type, position) builder */
  int n = 0;
  for (int32_t t = 0; t < all->len; ++t) {
    if (!types[t] || types[t]->kind != K_ENUM) continue;
    obj *b = build_with(&s, s.factories[best], types[t]);
    if (!b) b = build_fest_table(&s, types[t]);
    if (!b) b = build_fest(&s, types[t]);
    for (int f = 0; f < s.factory_n && !b; ++f)
      if (f != best) b = build_with(&s, s.factories[f], types[t]);
    if (!b) continue;
    fill_rec(&s, res, types[t], b, &recs[n]);
    if (!recs[n].id[0] || strncmp(recs[n].id, "not_used", 8) == 0) continue; /* the game's placeholders */
    n++;
  }
  g_res = NULL;
  g_res_context = NULL;
  if (!n) {
    free(recs);
    snprintf(error, error_size, "no bike could be built");
    return -1;
  }
  *out = recs;
  return n;
}

/* ---- bikes.txt ------------------------------------------------------------------------------ */

/* The file name at the end of a path inside the APK, safe to write into bike_assets/: a mod's
 * resource path can use either slash, and a name of only dots or one with a drive colon could
 * point outside the folder, so those become "-" (no art). */
static const char *path_base(const char *p) {
  for (const char *c = p; *c; ++c)
    if (*c == '/' || *c == '\\') p = c + 1;
  bool only_dots = true;
  for (const char *c = p; *c; ++c) {
    if (*c == ':') return "-";
    if (*c != '.') only_dots = false;
  }
  return only_dots ? "-" : p;
}

static uint8_t *apk_file(zip *zips, int zn, const char *path, size_t *size) {
  for (int z = zn - 1; z >= 0; --z) { /* a split APK's copy wins */
    const zip_entry *e = zip_find(&zips[z], path);
    if (e) return zip_read(&zips[z], e, size);
  }
  return NULL;
}

static bool write_bytes(const char *path, const uint8_t *d, size_t n) {
  FILE *f = fopen(path, "wb");
  if (!f) return false;
  const bool wrote = fwrite(d, 1, n, f) == n;
  return fclose(f) == 0 && wrote;
}

static void put_hex(FILE *f, float v) {
  uint32_t u;
  memcpy(&u, &v, 4);
  fprintf(f, " %08x", u);
}

static void write_rec(FILE *f, const bike_rec *r, const char *sprite, const char *wheel) {
  fprintf(f, "%d\t%s\t%s\t", r->type, r->id, r->name);
  put_hex(f, r->top);
  put_hex(f, r->power);
  put_hex(f, r->brake);
  put_hex(f, r->lean);
  put_hex(f, r->torque);
  put_hex(f, r->front_x);
  put_hex(f, r->rear_x);
  put_hex(f, r->grav_x);
  put_hex(f, r->grav_y);
  fprintf(f, " %d %d %d %d %d", r->unbreakable, r->body, r->reverse, r->all_wheel, r->extra);
  put_hex(f, r->scale);
  put_hex(f, r->off_x);
  put_hex(f, r->off_y);
  put_hex(f, r->crop_w);
  put_hex(f, r->crop_h);
  fprintf(f, "\t%s\t%s\n", sprite[0] ? sprite : "-", wheel[0] ? wheel : "-");
}

/* A bikes.txt line's parts: id, the number block, sprite and wheel file names. */
typedef struct bike_line {
  char *text; /* the whole line */
  char id[64], numbers[400], sprite[96], wheel[96];
} bike_line;

static int read_bike_lines(const char *path, bike_line **out) {
  *out = NULL;
  size_t size;
  uint8_t *d = read_file(path, &size);
  if (!d) return 0;
  char *text = (char *)zalloc(size + 1);
  memcpy(text, d, size);
  free(d);
  int cap = 64, n = 0;
  bike_line *lines = (bike_line *)zalloc(sizeof(bike_line) * (size_t)cap);
  for (char *l = text, *next; l && *l; l = next) {
    next = l + strcspn(l, "\r\n");
    if (*next) *next++ = 0;
    while (*next == '\r' || *next == '\n') ++next;
    if (strncmp(l, "BRBIKES", 7) == 0 || !*l) continue;
    if (n == cap) {
      cap *= 2;
      lines = (bike_line *)realloc(lines, sizeof(bike_line) * (size_t)cap);
    }
    bike_line *b = &lines[n];
    memset(b, 0, sizeof *b);
    const size_t len = strlen(l);
    b->text = (char *)zalloc(len + 1);
    memcpy(b->text, l, len);
    char *parts[6] = {0};
    int pn = 0;
    for (char *p = l; pn < 6;) {
      parts[pn++] = p;
      char *tab = strchr(p, '\t');
      if (!tab) break;
      *tab = 0;
      p = tab + 1;
    }
    if (pn < 6) continue;
    snprintf(b->id, sizeof b->id, "%s", parts[1]);
    snprintf(b->numbers, sizeof b->numbers, "%s", parts[3]);
    snprintf(b->sprite, sizeof b->sprite, "%s", parts[4]);
    snprintf(b->wheel, sizeof b->wheel, "%s", parts[5]);
    n++;
  }
  free(text);
  *out = lines;
  return n;
}

static void free_bike_lines(bike_line *l, int n) {
  for (int i = 0; i < n; ++i) free(l[i].text);
  free(l);
}

static bool file_equals(const char *path, const uint8_t *d, size_t n) {
  size_t m;
  uint8_t *e = read_file(path, &m);
  const bool same = e && m == n && memcmp(e, d, n) == 0;
  free(e);
  return same;
}

/* Opens the APK's resource table (for drawable ids). */
static uint8_t *open_res(zip *zips, int zn, arsc *res) {
  for (int z = 0; z < zn; ++z) {
    const zip_entry *e = zip_find(&zips[z], "resources.arsc");
    size_t s;
    uint8_t *d = e ? zip_read(&zips[z], e, &s) : NULL;
    if (d && arsc_open(res, d, s)) return d;
    free(d);
  }
  return NULL;
}

/* The Rainbow and Moon bikes as Bike Race Plus 10.2 (Android) builds them: 8.33.0 gives both the regular
 * bike's numbers, Plus gives Rainbow top speed 210, power 42, brake 20, lean 2 and gravity -11.25, and Moon
 * gravity -0.66015625 (0.165 of the regular -4, as the iOS Moon Bike). Applied on import, by id. */
static void plus_bike_stats(bike_rec *r) {
  if (strcmp(r->id, "rainbow") == 0) {
    r->top = 210.0f;
    r->power = 42.0f;
    r->brake = 20.0f;
    r->lean = 2.0f;
    r->grav_x = 0.0f;
    r->grav_y = -11.25f;
  } else if (strcmp(r->id, "moon") == 0) {
    r->grav_x = 0.0f;
    r->grav_y = -0.66015625f;
  }
}

/* Writes bikes.txt (layout in README.md) for every bike in the APK. Bikes added from other APKs
 * (ids with '@') are dropped, with their copied art: a reimport starts the bike list afresh.
 * Returns the number of the APK's bikes, or -1. */
static int import_bikes(zip *zips, int zn, const char *out_dir, char *error, size_t error_size) {
  arsc res;
  uint8_t *res_data = open_res(zips, zn, &res);
  bike_rec *recs = NULL;
  const int n = scan_bikes(res_data ? &res : NULL, &recs, error, error_size);
  if (n < 0) {
    free(res_data);
    return -1;
  }
  char asset_dir[1100], path[1200];
  snprintf(asset_dir, sizeof asset_dir, "%s/bike_assets", out_dir);
  br_mkdir(out_dir);
  br_mkdir(asset_dir);
  snprintf(path, sizeof path, "%s/bikes.txt", out_dir);
  bike_line *old = NULL;
  const int old_n = read_bike_lines(path, &old);
  FILE *f = fopen(path, "w");
  if (!f) {
    free(recs);
    free(res_data);
    free_bike_lines(old, old_n);
    snprintf(error, error_size, "cannot write %s", path);
    return -1;
  }
  fprintf(f, "BRBIKES 1\n");
  /* the added bikes' art goes first; the APK's own art is written after, so a name both share stays */
  for (int i = 0; i < old_n; ++i) {
    if (!strchr(old[i].id, '@')) continue;
    const char *files[2] = {old[i].sprite, old[i].wheel};
    for (int k = 0; k < 2; ++k) {
      if (!files[k][0] || strcmp(files[k], "-") == 0 || strchr(files[k], '/') || strchr(files[k], '\\') || strstr(files[k], ".."))
        continue; /* only plain file names inside bike_assets/ */
      char gone[1300];
      snprintf(gone, sizeof gone, "%s/%s", asset_dir, files[k]);
      remove(gone);
    }
  }
  for (int i = 0; i < n; ++i) {
    char sprite[96] = "", wheel[96] = "";
    const char *files[2] = {recs[i].sprite, recs[i].wheel};
    char *names[2] = {sprite, wheel};
    for (int k = 0; k < 2; ++k) {
      if (!files[k][0] || strcmp(path_base(files[k]), "-") == 0) continue;
      size_t sz;
      uint8_t *d = apk_file(zips, zn, files[k], &sz);
      char out[1300];
      snprintf(out, sizeof out, "%s/%s", asset_dir, path_base(files[k]));
      if (d && write_bytes(out, d, sz)) snprintf(names[k], 96, "%s", path_base(files[k]));
      free(d);
    }
    plus_bike_stats(&recs[i]);
    write_rec(f, &recs[i], sprite, wheel);
  }
  fclose(f);
  free_bike_lines(old, old_n);
  free(recs);
  free(res_data);
  return n;
}

/* Adds the APK's bikes that look new (stats, layout or art unlike every bike already listed) to
 * the end of bikes.txt, never replacing one: a mod that changes a bike under its old id becomes a
 * new entry. Their art is stored under a prefix so it cannot overwrite other bikes' art. */
static int add_bikes(zip *zips, int zn, const char *out_dir, const char *tag, char *error, size_t error_size) {
  char path[1200], asset_dir[1100];
  snprintf(path, sizeof path, "%s/bikes.txt", out_dir);
  snprintf(asset_dir, sizeof asset_dir, "%s/bike_assets", out_dir);
  bike_line *have = NULL;
  int have_n = read_bike_lines(path, &have);
  if (have_n <= 0) {
    free_bike_lines(have, have_n);
    snprintf(error, error_size, "Import Bike Race first (drop its APK on the start screen); bikes from other APKs are added to its bikes.");
    return -1;
  }
  arsc res;
  uint8_t *res_data = open_res(zips, zn, &res);
  bike_rec *recs = NULL;
  const int n = scan_bikes(res_data ? &res : NULL, &recs, error, error_size);
  if (n < 0) {
    free(res_data);
    free_bike_lines(have, have_n);
    return -1;
  }
  FILE *f = fopen(path, "a");
  if (!f) {
    free(recs);
    free(res_data);
    free_bike_lines(have, have_n);
    snprintf(error, error_size, "cannot write %s", path);
    return -1;
  }
  int added = 0;
  for (int i = 0; i < n; ++i) {
    bike_rec *r = &recs[i];
    /* the bike's numbers as bikes.txt writes them, to compare with the listed bikes */
    char numbers[400];
    {
      char buf[600];
      int len = 0;
      const float fl1[9] = {r->top, r->power, r->brake, r->lean, r->torque, r->front_x, r->rear_x, r->grav_x, r->grav_y};
      for (int k = 0; k < 9; ++k) {
        uint32_t u;
        memcpy(&u, &fl1[k], 4);
        len += snprintf(buf + len, sizeof buf - (size_t)len, " %08x", u);
      }
      len += snprintf(buf + len, sizeof buf - (size_t)len, " %d %d %d %d %d", r->unbreakable, r->body, r->reverse, r->all_wheel, r->extra);
      const float fl2[5] = {r->scale, r->off_x, r->off_y, r->crop_w, r->crop_h};
      for (int k = 0; k < 5; ++k) {
        uint32_t u;
        memcpy(&u, &fl2[k], 4);
        len += snprintf(buf + len, sizeof buf - (size_t)len, " %08x", u);
      }
      snprintf(numbers, sizeof numbers, "%s", buf);
    }
    size_t ssz = 0, wsz = 0;
    uint8_t *sd = r->sprite[0] ? apk_file(zips, zn, r->sprite, &ssz) : NULL;
    uint8_t *wd = r->wheel[0] ? apk_file(zips, zn, r->wheel, &wsz) : NULL;
    bool seen = false;
    for (int k = 0; k < have_n && !seen; ++k) {
      if (strcmp(have[k].numbers, numbers) != 0) continue;
      char p2[1300];
      bool art = true;
      if (sd) {
        snprintf(p2, sizeof p2, "%s/%s", asset_dir, have[k].sprite);
        art = strcmp(have[k].sprite, "-") != 0 && file_equals(p2, sd, ssz);
      } else art = strcmp(have[k].sprite, "-") == 0;
      if (art && wd) {
        snprintf(p2, sizeof p2, "%s/%s", asset_dir, have[k].wheel);
        art = strcmp(have[k].wheel, "-") != 0 && file_equals(p2, wd, wsz);
      } else if (art) art = strcmp(have[k].wheel, "-") == 0;
      seen = art;
    }
    if (!seen) {
      char sprite[96] = "", wheel[96] = "", out[1300];
      if (sd && strcmp(path_base(r->sprite), "-") != 0) {
        snprintf(sprite, sizeof sprite, "%s_%s", tag, path_base(r->sprite));
        snprintf(out, sizeof out, "%s/%s", asset_dir, sprite);
        if (!write_bytes(out, sd, ssz)) sprite[0] = 0;
      }
      if (wd && strcmp(path_base(r->wheel), "-") != 0) {
        snprintf(wheel, sizeof wheel, "%s_%s", tag, path_base(r->wheel));
        snprintf(out, sizeof out, "%s/%s", asset_dir, wheel);
        if (!write_bytes(out, wd, wsz)) wheel[0] = 0;
      }
      bike_rec named = *r;
      snprintf(named.id, sizeof named.id, "%.38s@%.24s", r->id, tag);
      snprintf(named.name, sizeof named.name, "%.60s (%.30s)", r->name, tag);
      write_rec(f, &named, sprite, wheel);
      /* later bikes of this APK compare against this one too */
      have = (bike_line *)realloc(have, sizeof(bike_line) * (size_t)(have_n + 1));
      bike_line *b = &have[have_n++];
      memset(b, 0, sizeof *b);
      snprintf(b->id, sizeof b->id, "%s", named.id);
      snprintf(b->numbers, sizeof b->numbers, "%s", numbers);
      snprintf(b->sprite, sizeof b->sprite, "%s", sprite[0] ? sprite : "-");
      snprintf(b->wheel, sizeof b->wheel, "%s", wheel[0] ? wheel : "-");
      added++;
    }
    free(sd);
    free(wd);
  }
  fclose(f);
  free(recs);
  free(res_data);
  free_bike_lines(have, have_n);
  return added;
}

/* The largest launcher icon across the APKs. */
static uint8_t *find_icon(zip *zips, int zn, size_t *size) {
  uint8_t *best = NULL;
  size_t best_size = 0;
  int best_w = 0;
  for (int z = 0; z < zn; ++z)
    for (int i = 0; i < zips[z].count; ++i) {
      const char *n = zips[z].e[i].name;
      if (strncmp(n, "res/", 4) != 0) continue;
      const char *base = strrchr(n, '/');
      base = base ? base + 1 : n;
      if (strcmp(base, "ic_launcher.png") != 0 && strcmp(base, "icon.png") != 0) continue;
      size_t s;
      uint8_t *d = zip_read(&zips[z], &zips[z].e[i], &s);
      if (!d) continue;
      int w = 0, h = 0, c = 0;
      if (stbi_info_from_memory(d, (int)s, &w, &h, &c) && w > best_w) {
        free(best);
        best = d;
        best_size = s;
        best_w = w;
      } else {
        free(d);
      }
    }
  *size = best_size;
  return best;
}

/* ============================================================================================
 * entry
 * ============================================================================================ */

static bool ends_with(const char *s, const char *suffix) {
  const size_t a = strlen(s), b = strlen(suffix);
  return a >= b && strcmp(s + a - b, suffix) == 0;
}

/* The opened APKs and the interpreter over their code. */
typedef struct apk_session {
  zip zips[32];
  int zn;
  vm machine;
  uint8_t *dex_data[64];
  int dn;
} apk_session;

static void session_close(apk_session *s) {
  /* The interpreter's objects are left to the process (a few MB; imports are one-offs). */
  for (int i = 0; i < s->dn; ++i) free(s->dex_data[i]);
  for (int z = 0; z < s->zn; ++z) zip_close(&s->zips[z]);
  V = NULL;
}

/* Opens the APKs (a .apks/.xapk bundle is a zip of APKs) and indexes their code for the
 * interpreter. On failure, writes the reason and closes what was opened. */
static bool session_open(apk_session *s, const char *const *paths, int path_count, const br_import_options *options, char *error,
                         size_t error_size) {
  memset(s, 0, sizeof *s);
  g_alloc_total = 0;
  g_alloc_limit = BR_ALLOC_CAP;
  if (error && error_size) error[0] = 0;
  g_err[0] = 0;
  for (int i = 0; i < path_count && s->zn < 32; ++i) {
    size_t size;
    uint8_t *data = read_file(paths[i], &size);
    if (!data) {
      snprintf(error, error_size, "Cannot read %s.", paths[i]);
      session_close(s);
      return false;
    }
    zip z;
    if (!zip_open_mem(&z, data, size, true)) {
      free(data);
      snprintf(error, error_size, "%s is not an APK (not a zip file).", paths[i]);
      session_close(s);
      return false;
    }
    bool bundle = false;
    for (int e = 0; e < z.count && s->zn < 32; ++e) {
      if (!ends_with(z.e[e].name, ".apk")) continue;
      bundle = true;
      size_t sz;
      uint8_t *inner = zip_read(&z, &z.e[e], &sz);
      if (inner && zip_open_mem(&s->zips[s->zn], inner, sz, true)) s->zn++;
      else free(inner);
    }
    if (bundle) zip_close(&z);
    else s->zips[s->zn++] = z;
  }
  if (options && options->progress) options->progress(options->user, 0.02f, "Reading the game's code");
  V = &s->machine;
  for (int z = 0; z < s->zn; ++z)
    for (int k = 1; k < 64 && s->dn < 64; ++k) {
      char name[32];
      if (k == 1) snprintf(name, sizeof name, "classes.dex");
      else snprintf(name, sizeof name, "classes%d.dex", k);
      const zip_entry *e = zip_find(&s->zips[z], name);
      if (!e) break;
      size_t sz;
      uint8_t *d = zip_read(&s->zips[z], e, &sz);
      if (!d) break;
      if (!V->dexes) V->dexes = (dex *)zalloc(sizeof(dex) * 64);
      if (!dex_open(&V->dexes[s->dn], d, sz)) {
        free(d);
        break;
      }
      s->dex_data[s->dn++] = d;
    }
  V->dex_n = s->dn;
  if (s->dn == 0) {
    snprintf(error, error_size, "No game code found. Drop the Bike Race APK (base.apk), or a .apks/.xapk bundle.");
    session_close(s);
    return false;
  }
  /* class index across all dex files */
  size_t total = 0;
  for (int i = 0; i < s->dn; ++i) total += V->dexes[i].cls_n;
  V->idx_cap = 1;
  while (V->idx_cap < total * 2 + 16) V->idx_cap <<= 1;
  V->idx = zalloc(sizeof(*V->idx) * V->idx_cap);
  V->tab_cap = V->idx_cap * 2;
  V->tab = (cls **)zalloc(sizeof(cls *) * V->tab_cap);
  for (int i = 0; i < s->dn; ++i)
    for (uint32_t c = 0; c < V->dexes[i].cls_n; ++c) idx_add(dex_type(&V->dexes[i], rd32(V->dexes[i].d + V->dexes[i].cls_off + c * 32)), i, c);
  V->budget = 400000000ull;
  return true;
}

/* The versionName in an APK's AndroidManifest.xml (Android's binary XML: a string pool, the attributes'
 * resource ids, then the elements), ASCII only. False without one, as in a split's manifest. */
static bool manifest_version(const uint8_t *d, size_t size, char *out, size_t out_size) {
  const uint32_t version_name = 0x0101021c;
  size_t pool = 0, pool_size = 0, ids = 0, id_count = 0;
  if (size < 8 || rd16(d) != 0x0003) return false;
  for (size_t at = 8; at + 8 <= size;) {
    const uint32_t type = rd16(d + at), chunk = rd32(d + at + 4);
    if (chunk < 8 || chunk > size - at) return false;
    if (type == 0x0001 && !pool) {
      if (chunk < 28) return false;
      pool = at, pool_size = chunk;
    } else if (type == 0x0180) {
      ids = at + 8, id_count = (chunk - 8) / 4;
    } else if (type == 0x0102) { /* the first element is <manifest> */
      if (chunk < 36 || !pool) return false;
      const size_t first = at + 16 + rd16(d + at + 24), step = rd16(d + at + 26), count = rd16(d + at + 28);
      if (step < 20) return false;
      for (size_t i = 0; i < count; ++i) {
        const size_t a = first + i * step;
        if (a + 20 > at + chunk) return false;
        const uint32_t name = rd32(d + a + 4), text = rd32(d + a + 16);
        if (name >= id_count || rd32(d + ids + name * 4) != version_name) continue;
        if (d[a + 15] != 0x03 || text >= rd32(d + pool + 8)) return false; /* not a plain string */
        const bool utf8 = (rd32(d + pool + 16) & 0x100) != 0;
        if (28 + ((size_t)text + 1) * 4 > pool_size) return false;
        size_t s = (size_t)rd32(d + pool + 20) + rd32(d + pool + 28 + (size_t)text * 4);
        s += 2; /* the length: a version is short, so one u16, or in UTF-8 two bytes */
        size_t n = 0;
        for (; n + 1 < out_size && s + 2 <= pool_size; s += utf8 ? 1 : 2) {
          const uint32_t c = utf8 ? d[pool + s] : rd16(d + pool + s);
          if (c < 0x20 || c > 0x7e) break;
          out[n++] = (char)c;
        }
        out[n] = '\0';
        return n > 0;
      }
      return false;
    }
    at += chunk;
  }
  return false;
}

/* The game's version ("8.33.0"), from whichever of the APKs says it; "" when none does. */
static void read_version(zip *zips, int zn, char *version, size_t version_size) {
  version[0] = '\0';
  for (int z = 0; z < zn && !version[0]; ++z) {
    const zip_entry *e = zip_find(&zips[z], "AndroidManifest.xml");
    size_t size = 0;
    uint8_t *d = e ? zip_read(&zips[z], e, &size) : NULL;
    if (d && !manifest_version(d, size, version, version_size)) version[0] = '\0';
    free(d);
  }
}

static bool version_newer(const char *version, const char *than) {
  int a[3] = {0}, b[3] = {0};
  sscanf(version, "%d.%d.%d", &a[0], &a[1], &a[2]);
  sscanf(than, "%d.%d.%d", &b[0], &b[1], &b[2]);
  for (int i = 0; i < 3; ++i)
    if (a[i] != b[i]) return a[i] > b[i];
  return false;
}

/* apk_version.txt: what the imported game's version is. Gone when the APK does not say. */
static void write_version(const char *version, const char *out_dir) {
  char path[1200];
  snprintf(path, sizeof path, "%s/apk_version.txt", out_dir);
  if (!version[0] || !write_bytes(path, (const uint8_t *)version, strlen(version))) remove(path);
}

int br_import_apks(const char *const *paths, int path_count, const char *out_dir, const br_import_options *options, char *error, size_t error_size) {
  apk_session *s = (apk_session *)zalloc(sizeof *s);
  if (!session_open(s, paths, path_count, options, error, error_size)) {
    free(s);
    return -1;
  }
  char version[64];
  read_version(s->zips, s->zn, version, sizeof version);
  if (version_newer(version, BR_NEWEST_VERSION)) {
    snprintf(error, error_size, "That APK is Bike Race %s. The newest version that works here is " BR_NEWEST_VERSION
             ": newer ones may have physics changes FrameTee does not have yet.", version);
    session_close(s);
    free(s);
    return -1;
  }
  if (options && options->progress) options->progress(options->user, 0.08f, "Building tracks");
  char warn[400] = "";
  const int tracks = import_tracks(out_dir, options, warn, sizeof warn);
  if (tracks < 0) {
    snprintf(error, error_size, "%s", warn);
  } else {
    if (warn[0] && error) snprintf(error, error_size, "%s", warn);
    write_version(version, out_dir);
    if (options && options->progress) options->progress(options->user, 0.97f, "Thumbnail");
    size_t isz;
    uint8_t *icon = find_icon(s->zips, s->zn, &isz);
    if (icon) {
      char path[1200];
      snprintf(path, sizeof path, "%s/thumbnail.png", out_dir);
      write_thumbnail(icon, isz, path);
      free(icon);
    }

    /* Extract bike assets */
    if (options && options->progress) options->progress(options->user, 0.98f, "Bike assets");
    import_bike_assets(s->zips, s->zn, out_dir, options, warn, sizeof warn);
    import_phase_art(s->zips, s->zn, out_dir);

    /* Bikes: physics and render layout from the game's own bike code (modded bikes included). */
    if (options && options->progress) options->progress(options->user, 0.99f, "Bikes");
    char bike_err[200] = "";
    if (import_bikes(s->zips, s->zn, out_dir, bike_err, sizeof bike_err) < 0 && error && !error[0])
      snprintf(error, error_size, "Bikes were not imported (%s); the bikes from the last import (or the built-in table) are used.", bike_err);
  }
  session_close(s);
  free(s);
  return tracks;
}

/* A short tag for an APK's added bikes, from its file name: letters and digits only. */
static void apk_tag(const char *path, char *out, size_t size) {
  const char *b = path;
  for (const char *p = path; *p; ++p)
    if (*p == '/' || *p == '\\') b = p + 1;
  size_t n = 0;
  for (const char *p = b; *p && *p != '.' && n + 1 < size && n < 24; ++p)
    if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9')) out[n++] = *p;
  if (!n) n = (size_t)snprintf(out, size, "apk");
  out[n] = 0;
}

int br_import_add_bikes(const char *const *paths, int path_count, const char *out_dir, const br_import_options *options, char *error,
                        size_t error_size) {
  if (path_count <= 0) return -1;
  apk_session *s = (apk_session *)zalloc(sizeof *s);
  if (!session_open(s, paths, path_count, options, error, error_size)) {
    free(s);
    return -1;
  }
  if (options && options->progress) options->progress(options->user, 0.3f, "Building the APK's bikes");
  char tag[32];
  apk_tag(paths[0], tag, sizeof tag);
  int added = add_bikes(s->zips, s->zn, out_dir, tag, error, error_size);
  /* Bike Race Deluxe's own bikes cannot be read from it, but its Phase Bike is one of the built-in ones: its art is enough. */
  if (import_phase_art(s->zips, s->zn, out_dir)) {
    if (added < 0) added = 0;
    snprintf(error, error_size, "Added the Phase Bike's art.");
  } else if (added >= 0 && error_size) {
    error[0] = 0;
  }
  session_close(s);
  free(s);
  return added;
}
