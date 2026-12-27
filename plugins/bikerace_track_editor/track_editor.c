/* Bike Race Track Editor: a FrameTee plugin.
 *
 * Edits the open level's lines right in the viewport, live: every change goes straight into the
 * level (the Bike Race module's br_edit_set_level_track), so the bike rides it at once, the track is drawn
 * as it now is, and saving the project keeps it. Each change is one step of the editor's own undo
 * history (Ctrl+Z / Ctrl+Y), mixed in with timeline edits.
 *
 * Nothing reaches the viewport's mouse or keys until "Edit track" is ticked.
 *
 * The plugin reads the level from the module's memory: the first member of its serialized world
 * is the ft_level pointer, and an ft_level starts with its br_track (games/bikerace/
 * bikerace_game.c). level_mirror copies the start of that struct and has to be kept in step with
 * it; level_plausible() checks it against the level's own file bytes and refuses one that does not
 * match. Coordinates are the game's (y up); the module draws game point g at view
 * (g.x - origin.x, origin.y - g.y).
 */
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <include_cimgui.h>
#include "plugin_api.h"
#include <user_interface/undo_redo.h> /* undo_command_t: a change is a step of the editor's history */

#include "br_sim.h"

#define TE_NAME "Bike Race Track Editor"
#define GRAB_PX 9.f /* how near a point or line the mouse has to be to take it */
#define MIN_LINE 0.01f
#define PI_F 3.14159265358979f

/* ---- the module's level, as bikerace_game.c lays it out --------------------------------- */

typedef struct level_mirror {
  br_track track;
  void *track_visual;
  int32_t track_visual_count;
  char id[64];
  char name[64];
  int world, level;
  br_vec origin;
  float view_w, view_h;
  uint8_t *raw;
  size_t raw_size;
} level_mirror;

typedef bool (*set_track_fn)(void *level, const void *bytes, size_t size, ft_world *initial);
typedef float (*best_time_fn)(void);
typedef const char *(*uploaded_code_fn)(void);
typedef bool (*upload_fn)(const void *level, float best, bool overwrite);
typedef int (*upload_poll_fn)(char *text, size_t size);

/* ---- state -------------------------------------------------------------------------------------- */

typedef struct seg {
  float ax, ay, bx, by;
} seg;

typedef struct end_ref {
  int seg, k; /* k: 0 = a, 1 = b */
} end_ref;

enum { TOOL_SELECT, TOOL_DRAW, TOOL_BEND, TOOL_CIRCLE, TOOL_COUNT };
static const char *const kToolNames[TOOL_COUNT] = {"Select  Q", "Draw  E", "Bend  B", "Circle  G"};
static const ImGuiKey kToolKeys[TOOL_COUNT] = {ImGuiKey_Q, ImGuiKey_E, ImGuiKey_B, ImGuiKey_G};
static const char *const kToolHelp[TOOL_COUNT] = {
    "Drag a point, a line, the start (green dot) or the finish; drag on empty space to box-select.\n"
    "Click selects, Shift adds, double-click takes every line joined to it. Alt while dragging leaves a copy.\n"
    "Arrows nudge (Shift: further), R turns by 15 degrees (Shift: back), M mirrors, F flips.\n"
    "Ctrl+A all, Ctrl+C / X / V copy, cut and paste at the mouse, Ctrl+D duplicate, Delete.",
    "Each click adds a line. Right click, Esc or clicking the last point again stops.\n"
    "Shift locks the angle to 15 degree steps, Backspace takes the last line back.\n"
    "Left to right is ground, right to left is ceiling.",
    "Drag a line, or the point where two lines meet: it bends into a curve through the mouse.",
    "Click two points (opposite sides of the circle), move round to sweep the arc, click to finish. Esc cancels.",
};

enum { DRAG_NONE, DRAG_BOX, DRAG_MOVE, DRAG_POINT, DRAG_START, DRAG_FINISH, DRAG_BEND };

typedef struct plugin {
  tas_context_t *ctx;
  const tas_api_t *api;
  bool show_window;
  bool edit;
  int keys_claimed; /* how many: 0 without the editor, more while Ctrl is held */
  bool snap_ends, snap_grid;
  float grid, piece;
  int tool;

  set_track_fn set_track;
  best_time_fn best_time;
  uploaded_code_fn uploaded_code;
  upload_fn upload;
  upload_poll_fn upload_poll;
  float upload_time;
  bool uploading;
  const level_mirror *lvl;
  const uint8_t *lvl_raw;
  br_vec origin;

  seg *segs;
  uint8_t *sel;
  int n, cap;
  br_vec start, finish;
  uint8_t header[40];

  /* tools */
  bool chain;
  br_vec chain_pt;
  int circle_stage;
  br_vec circle_a, circle_b;
  float circle_last, circle_sweep, circle_shown;

  int drag;
  bool drag_shift, drag_moved;
  br_vec press, drag_cur, anchor;
  end_ref *ends;
  int ends_n, ends_cap;
  br_vec point_new;
  int bend_i, bend_j; /* bend_j < 0: one line bent from a point along it */
  br_vec bend_a, bend_b, bend_m;
  bool bend_forward;

  /* hover */
  br_vec mouse;
  bool mouse_in;
  bool ring;
  br_vec ring_pt;
  int hover_seg;
  float px;

  seg *clip; /* copied lines */
  int clip_n;

  char status[300];
  vec2 *pts;
  int pts_cap;
} plugin;

static void set_status(plugin *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_status(plugin *p, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(p->status, sizeof(p->status), fmt, ap);
  va_end(ap);
}

/* ---- bytes --------------------------------------------------------------------------------------- */

static float rd_f32(const uint8_t *b) {
  const uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
  float f;
  memcpy(&f, &u, 4);
  return f;
}

static void wr_f32(uint8_t *b, float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  b[0] = (uint8_t)(u >> 24), b[1] = (uint8_t)(u >> 16), b[2] = (uint8_t)(u >> 8), b[3] = (uint8_t)u;
}

static bool reserve(plugin *p, int n) {
  if (n <= p->cap) return true;
  int cap = p->cap ? p->cap : 256;
  while (cap < n) cap *= 2;
  seg *s = (seg *)realloc(p->segs, sizeof(seg) * (size_t)cap);
  if (!s) return false;
  p->segs = s;
  uint8_t *sel = (uint8_t *)realloc(p->sel, (size_t)cap);
  if (!sel) return false;
  memset(sel + p->cap, 0, (size_t)(cap - p->cap));
  p->sel = sel;
  p->cap = cap;
  return true;
}

static uint8_t *track_bytes(const plugin *p, size_t *size) {
  *size = 40 + (size_t)p->n * 16;
  uint8_t *b = (uint8_t *)malloc(*size);
  if (!b) return NULL;
  memcpy(b, p->header, 40);
  wr_f32(b, 40.f); /* every line from byte 40 on gets read */
  wr_f32(b + 24, p->start.x), wr_f32(b + 28, p->start.y);
  wr_f32(b + 32, p->finish.x), wr_f32(b + 36, p->finish.y);
  for (int i = 0; i < p->n; ++i) {
    uint8_t *q = b + 40 + (size_t)i * 16;
    wr_f32(q, p->segs[i].ax), wr_f32(q + 4, p->segs[i].ay), wr_f32(q + 8, p->segs[i].bx), wr_f32(q + 12, p->segs[i].by);
  }
  return b;
}

/* Reads a track's bytes into the editor (the selection is cleared). */
static void read_bytes(plugin *p, const uint8_t *b, size_t size) {
  const int n = size >= 40 ? (int)((size - 40) / 16) : 0;
  if (size < 40 || !reserve(p, n)) return;
  memcpy(p->header, b, 40);
  p->start = (br_vec){rd_f32(b + 24), rd_f32(b + 28)};
  p->finish = (br_vec){rd_f32(b + 32), rd_f32(b + 36)};
  for (int i = 0; i < n; ++i) {
    const uint8_t *q = b + 40 + (size_t)i * 16;
    p->segs[i] = (seg){rd_f32(q), rd_f32(q + 4), rd_f32(q + 8), rd_f32(q + 12)};
  }
  p->n = n;
  if (p->cap) memset(p->sel, 0, (size_t)p->cap);
}

/* ---- geometry ------------------------------------------------------------------------------------ */

static br_vec end_of(const seg *s, int k) { return k ? (br_vec){s->bx, s->by} : (br_vec){s->ax, s->ay}; }

static void set_end(seg *s, int k, br_vec v) {
  if (k) s->bx = v.x, s->by = v.y;
  else s->ax = v.x, s->ay = v.y;
}

static float dist(br_vec a, br_vec b) { return hypotf(b.x - a.x, b.y - a.y); }

static float seg_t(br_vec q, const seg *s) {
  const float vx = s->bx - s->ax, vy = s->by - s->ay, l = vx * vx + vy * vy;
  const float t = l == 0.f ? 0.f : ((q.x - s->ax) * vx + (q.y - s->ay) * vy) / l;
  return t < 0.f ? 0.f : t > 1.f ? 1.f : t;
}

static float seg_dist(br_vec q, const seg *s) {
  const float t = seg_t(q, s);
  return dist(q, (br_vec){s->ax + (s->bx - s->ax) * t, s->ay + (s->by - s->ay) * t});
}

static bool seg_hits_box(const seg *s, float x0, float y0, float x1, float y1) {
  const float ax = s->ax, ay = s->ay, bx = s->bx, by = s->by;
  if (fmaxf(ax, bx) < x0 || fminf(ax, bx) > x1 || fmaxf(ay, by) < y0 || fminf(ay, by) > y1) return false;
  if ((ax >= x0 && ax <= x1 && ay >= y0 && ay <= y1) || (bx >= x0 && bx <= x1 && by >= y0 && by <= y1)) return true;
  const float dx = bx - ax, dy = by - ay;
  float t0 = 0.f, t1 = 1.f;
  const float pq[4][2] = {{-dx, ax - x0}, {dx, x1 - ax}, {-dy, ay - y0}, {dy, y1 - ay}};
  for (int i = 0; i < 4; ++i) {
    if (pq[i][0] == 0.f) {
      if (pq[i][1] < 0.f) return false;
    } else {
      const float r = pq[i][1] / pq[i][0];
      if (pq[i][0] < 0.f) t0 = fmaxf(t0, r);
      else t1 = fminf(t1, r);
      if (t0 > t1) return false;
    }
  }
  return true;
}

static int sel_count(const plugin *p) {
  int c = 0;
  for (int i = 0; i < p->n; ++i) c += p->sel[i] != 0;
  return c;
}

static void clear_sel(plugin *p) {
  if (p->n) memset(p->sel, 0, (size_t)p->n);
}

/* ---- the level ---------------------------------------------------------------------------------- */

static const level_mirror *current_level(const plugin *p) {
  const ft_world *w = p->api->get_initial_world();
  if (!w) return NULL;
  static uint8_t buf[16384];
  if (p->api->serialize_world(w, buf, sizeof(buf)) < sizeof(void *)) return NULL;
  const level_mirror *l;
  memcpy(&l, buf, sizeof(l));
  return l;
}

/* The mirror is right when the level's track agrees with its own file bytes. */
static bool level_plausible(const level_mirror *l) {
  if (!l || !l->raw || l->raw_size < 40 || l->track.seg_count < 0 || !l->track.segs) return false;
  if (!memchr(l->id, 0, sizeof(l->id))) return false;
  if ((size_t)l->track.seg_count != (l->raw_size - 40) / 16) return false;
  return rd_f32(l->raw + 24) == l->track.start.x && rd_f32(l->raw + 28) == l->track.start.y &&
         rd_f32(l->raw + 32) == l->track.finish.x && rd_f32(l->raw + 36) == l->track.finish.y &&
         (l->track.seg_count == 0 ||
          (rd_f32(l->raw + 40) == l->track.segs[0].a.x && rd_f32(l->raw + 44) == l->track.segs[0].a.y));
}

static void reset_tools(plugin *p) {
  p->chain = false;
  p->circle_stage = 0;
  p->drag = DRAG_NONE;
}

typedef void (*any_fn)(void);
static any_fn module_fn(const char *name) {
#ifdef _WIN32
  HMODULE m = GetModuleHandleA("bikerace.dll");
  return m ? (any_fn)(void (*)(void))GetProcAddress(m, name) : NULL;
#else
  return (any_fn)dlsym(RTLD_DEFAULT, name);
#endif
}

/* Follows the open level: a new one (or one changed by anything but this plugin) is read afresh. */
static void attach(plugin *p) {
  const level_mirror *l = current_level(p);
  if (l && !level_plausible(l)) l = NULL;
  if (l != p->lvl || (l && l->raw != p->lvl_raw)) {
    p->lvl = l;
    p->lvl_raw = l ? l->raw : NULL;
    reset_tools(p);
    if (l) read_bytes(p, l->raw, l->raw_size);
  }
  if (l) p->origin = l->origin;
  if (!p->set_track) {
    p->set_track = (set_track_fn)module_fn("br_edit_set_level_track");
    p->best_time = (best_time_fn)module_fn("br_edit_best_time");
    p->uploaded_code = (uploaded_code_fn)module_fn("br_edit_uploaded_code");
    p->upload = (upload_fn)module_fn("br_edit_upload");
    p->upload_poll = (upload_poll_fn)module_fn("br_edit_upload_poll");
  }
}

/* ---- changes, through the level and the editor's undo history ---------------------------------- */

typedef struct edit_cmd {
  undo_command_t base;
  plugin *p;
  const level_mirror *lvl;
  uint8_t *before, *after;
  size_t before_size, after_size;
} edit_cmd;

static bool put_level(plugin *p, const uint8_t *b, size_t size) {
  if (!p->set_track || !p->lvl) return false;
  level_mirror *l = (level_mirror *)p->lvl; /* the level the timeline's worlds run on */
  if (!p->set_track(l, b, size, (ft_world *)p->api->get_initial_world())) return false;
  if (l->raw_size != size || memcmp(l->raw, b, size) != 0) return false; /* it has to be in the level now */
  p->lvl_raw = l->raw; /* the module's new copy: attach() must not read it back over the selection */
  return true;
}

static void cmd_apply(edit_cmd *c, bool undo) {
  plugin *p = c->p;
  if (p->lvl != c->lvl) return; /* the level it was made on is gone */
  const uint8_t *b = undo ? c->before : c->after;
  const size_t size = undo ? c->before_size : c->after_size;
  reset_tools(p);
  read_bytes(p, b, size);
  put_level(p, b, size);
}

static void cmd_undo(void *cmd, void *ts) {
  (void)ts;
  cmd_apply((edit_cmd *)cmd, true);
}

static void cmd_redo(void *cmd, void *ts) {
  (void)ts;
  cmd_apply((edit_cmd *)cmd, false);
}

static void cmd_cleanup(void *cmd) {
  edit_cmd *c = (edit_cmd *)cmd;
  free(c->before);
  free(c->after);
}

/* ---- line order: the game's broad phase -------------------------------------------------------------
 *
 * The game finds the lines near a wheel through x-buckets whose boundaries are every distinct line end x,
 * sorted -- all but one: the value that first appears latest in the line list stays at the end, unsorted
 * (br_sim.c build_buckets). A line with an end at that value is missing from the bucket it spans, so the
 * wheels go through it. Real tracks keep that value at their far end; a line appended to the list would
 * take it over and become such a ghost. So edits keep the level's "last value" where it was: lines that
 * would bring a new value in after it move to just before the line that brings it in. That leaves the
 * order of the level's own lines, and so the physics of the untouched track, exactly as the game has it.
 * When the edit removed that value, the order is rebuilt round the largest x, which has no ghost at all. */

typedef struct edge_first {
  float value;
  int32_t order; /* 2 * line + (0 for min x, 1 for max x) */
} edge_first;

static int edge_first_cmp(const void *a, const void *b) {
  const edge_first *x = (const edge_first *)a, *y = (const edge_first *)b;
  if (x->value != y->value) return x->value < y->value ? -1 : 1;
  return (x->order > y->order) - (x->order < y->order);
}

/* Every distinct line end x with where it first appears, sorted by value; returns how many. */
static int first_appearances(const plugin *p, edge_first **out) {
  edge_first *e = (edge_first *)malloc(sizeof(edge_first) * (size_t)(2 * p->n + 1));
  if (!e) return 0;
  for (int i = 0; i < p->n; ++i) {
    e[2 * i] = (edge_first){fminf(p->segs[i].ax, p->segs[i].bx), 2 * i};
    e[2 * i + 1] = (edge_first){fmaxf(p->segs[i].ax, p->segs[i].bx), 2 * i + 1};
  }
  qsort(e, (size_t)(2 * p->n), sizeof(edge_first), edge_first_cmp);
  int d = 0;
  for (int i = 0; i < 2 * p->n; ++i)
    if (d == 0 || e[i].value != e[d - 1].value) e[d++] = e[i];
  *out = e;
  return d;
}

/* The value the game leaves unsorted: the one whose first appearance is latest. */
static bool last_value(const plugin *p, float *out) {
  edge_first *e = NULL;
  const int d = first_appearances(p, &e);
  if (d <= 0) {
    free(e);
    return false;
  }
  int last = 0;
  for (int i = 1; i < d; ++i)
    if (e[i].order > e[last].order) last = i;
  *out = e[last].value;
  free(e);
  return true;
}

/* Moves the lines that bring in a value after `keep` first appears to just before the line it first
 * appears on (keeping their order and selection), so `keep` stays the game's unsorted value. */
static void keep_last_value(plugin *p, float keep) {
  for (int pass = 0; pass < 3; ++pass) {
    edge_first *e = NULL;
    const int d = first_appearances(p, &e);
    int32_t keep_order = -1, last_order = -1;
    for (int i = 0; i < d; ++i) {
      if (e[i].value == keep) keep_order = e[i].order;
      if (e[i].order > last_order) last_order = e[i].order;
    }
    if (keep_order < 0 || last_order == keep_order) {
      free(e);
      return;
    }
    const int anchor = keep_order / 2;
    uint8_t *move = (uint8_t *)calloc((size_t)p->n, 1);
    seg *tmp = (seg *)malloc(sizeof(seg) * (size_t)p->n);
    uint8_t *tsel = (uint8_t *)malloc((size_t)p->n);
    if (!move || !tmp || !tsel) {
      free(e), free(move), free(tmp), free(tsel);
      return;
    }
    for (int i = 0; i < d; ++i)
      if (e[i].order > keep_order) move[e[i].order / 2] = 1;
    free(e);
    int w = 0;
    for (int i = 0; i < anchor; ++i) tmp[w] = p->segs[i], tsel[w++] = p->sel[i];
    for (int i = anchor; i < p->n; ++i)
      if (move[i]) tmp[w] = p->segs[i], tsel[w++] = p->sel[i];
    for (int i = anchor; i < p->n; ++i)
      if (!move[i]) tmp[w] = p->segs[i], tsel[w++] = p->sel[i];
    memcpy(p->segs, tmp, sizeof(seg) * (size_t)p->n);
    memcpy(p->sel, tsel, (size_t)p->n);
    free(move), free(tmp), free(tsel);
  }
}

static float max_x(const plugin *p) {
  float hi = -INFINITY;
  for (int i = 0; i < p->n; ++i) hi = fmaxf(hi, fmaxf(p->segs[i].ax, p->segs[i].bx));
  return hi;
}

/* `clean_before`: the unsorted value was the largest x, so the level had no ghost lines: it keeps none,
 * even when the edit reaches past its end. Otherwise (some game levels end that way) the level's own
 * unsorted value is kept, so its ghost lines stay exactly as the game has them. */
static void fix_line_order(plugin *p, bool had_last, float last_before, bool clean_before) {
  if (p->n <= 1) return;
  if (clean_before) {
    keep_last_value(p, max_x(p));
    return;
  }
  bool present = false;
  if (had_last)
    for (int i = 0; i < p->n && !present; ++i)
      present = fminf(p->segs[i].ax, p->segs[i].bx) == last_before || fmaxf(p->segs[i].ax, p->segs[i].bx) == last_before;
  if (present) {
    keep_last_value(p, last_before);
    return;
  }
  keep_last_value(p, max_x(p)); /* the old value is gone: build round the largest x, which leaves no ghost */
}

/* Taken before changing the lines, start or finish: what undo goes back to. */
typedef struct pending {
  uint8_t *before;
  size_t size;
  bool had_last, clean_before;
  float last_before;
} pending;

static pending begin_edit(plugin *p) {
  pending e = {NULL, 0, false, false, 0.f};
  if (p->lvl && p->lvl->raw && (e.before = (uint8_t *)malloc(p->lvl->raw_size))) {
    memcpy(e.before, p->lvl->raw, p->lvl->raw_size);
    e.size = p->lvl->raw_size;
  }
  e.had_last = last_value(p, &e.last_before);
  e.clean_before = e.had_last && e.last_before == max_x(p);
  return e;
}

/* Puts the edited track into the level and records the step; puts the old one back if that fails. */
static bool end_edit(plugin *p, pending e, const char *what) {
  if (!e.before) return false;
  fix_line_order(p, e.had_last, e.last_before, e.clean_before);
  size_t size;
  uint8_t *after = track_bytes(p, &size);
  if (!after || !put_level(p, after, size)) {
    read_bytes(p, e.before, e.size);
    free(e.before);
    free(after);
    set_status(p, "%s", p->set_track ? "The level did not take that change." : "This Bike Race module has no live editing: rebuild it.");
    return false;
  }
  edit_cmd *c = (edit_cmd *)calloc(1, sizeof(*c));
  if (c) {
    snprintf(c->base.description, sizeof(c->base.description), "Track: %s", what);
    c->base.undo = cmd_undo;
    c->base.redo = cmd_redo;
    c->base.cleanup = cmd_cleanup;
    c->p = p;
    c->lvl = p->lvl;
    c->before = e.before;
    c->before_size = e.size;
    c->after = after;
    c->after_size = size;
    p->api->register_undo_command(&c->base);
  } else {
    free(e.before);
    free(after);
  }
  set_status(p, "%s", what);
  return true;
}

/* Adds a polyline (skipping lines too short to matter) and selects it. */
static void add_polyline(plugin *p, const br_vec *v, int count) {
  if (!reserve(p, p->n + count)) return;
  clear_sel(p);
  for (int i = 0; i + 1 < count; ++i) {
    if (dist(v[i], v[i + 1]) < MIN_LINE) continue;
    p->segs[p->n] = (seg){v[i].x, v[i].y, v[i + 1].x, v[i + 1].y};
    p->sel[p->n++] = 1;
  }
}

static void remove_marked(plugin *p, const uint8_t *mark) {
  int w = 0;
  for (int i = 0; i < p->n; ++i) {
    if (mark[i]) continue;
    p->segs[w] = p->segs[i];
    p->sel[w] = p->sel[i];
    ++w;
  }
  p->n = w;
}

static void delete_selection(plugin *p) {
  const int c = sel_count(p);
  if (!c) return;
  uint8_t *mark = (uint8_t *)malloc((size_t)p->n);
  if (!mark) return;
  memcpy(mark, p->sel, (size_t)p->n);
  pending e = begin_edit(p);
  remove_marked(p, mark);
  free(mark);
  clear_sel(p);
  char what[64];
  snprintf(what, sizeof(what), "deleted %d line%s", c, c == 1 ? "" : "s");
  end_edit(p, e, what);
}

static void flip_selection(plugin *p) {
  const int c = sel_count(p);
  if (!c) return;
  pending e = begin_edit(p);
  for (int i = 0; i < p->n; ++i)
    if (p->sel[i]) p->segs[i] = (seg){p->segs[i].bx, p->segs[i].by, p->segs[i].ax, p->segs[i].ay};
  end_edit(p, e, c == 1 ? "flipped a line" : "flipped lines");
}

/* Adds copies of lines, moved by `off`, and selects them alone. */
static void add_copies(plugin *p, const seg *s, int count, br_vec off, const char *what) {
  if (count <= 0 || !reserve(p, p->n + count)) return;
  pending e = begin_edit(p);
  clear_sel(p);
  for (int i = 0; i < count; ++i) {
    p->segs[p->n] = (seg){s[i].ax + off.x, s[i].ay + off.y, s[i].bx + off.x, s[i].by + off.y};
    p->sel[p->n++] = 1;
  }
  end_edit(p, e, what);
}

static seg *selected_segs(const plugin *p, int *count) {
  *count = 0;
  seg *s = (seg *)malloc(sizeof(seg) * (size_t)(p->n + 1));
  for (int i = 0; s && i < p->n; ++i)
    if (p->sel[i]) s[(*count)++] = p->segs[i];
  return s;
}

static void copy_selection(plugin *p) {
  int count;
  seg *s = selected_segs(p, &count);
  if (!count) {
    free(s);
    return;
  }
  free(p->clip);
  p->clip = s, p->clip_n = count;
  set_status(p, "copied %d line%s", count, count == 1 ? "" : "s");
}

/* The selection's (or any lines') box. */
static bool box_of(const seg *s, const uint8_t *only, int n, br_vec *lo, br_vec *hi) {
  *lo = (br_vec){INFINITY, INFINITY}, *hi = (br_vec){-INFINITY, -INFINITY};
  for (int i = 0; i < n; ++i) {
    if (only && !only[i]) continue;
    *lo = (br_vec){fminf(lo->x, fminf(s[i].ax, s[i].bx)), fminf(lo->y, fminf(s[i].ay, s[i].by))};
    *hi = (br_vec){fmaxf(hi->x, fmaxf(s[i].ax, s[i].bx)), fmaxf(hi->y, fmaxf(s[i].ay, s[i].by))};
  }
  return hi->x >= lo->x;
}

static void duplicate_selection(plugin *p) {
  int count;
  seg *s = selected_segs(p, &count);
  const float step = p->snap_grid && p->grid > 0.f ? p->grid : 0.5f;
  add_copies(p, s, count, (br_vec){step, step}, "duplicated");
  free(s);
}

static void nudge_selection(plugin *p, float dx, float dy) {
  if (!sel_count(p)) return;
  pending e = begin_edit(p);
  for (int i = 0; i < p->n; ++i)
    if (p->sel[i]) p->segs[i].ax += dx, p->segs[i].bx += dx, p->segs[i].ay += dy, p->segs[i].by += dy;
  end_edit(p, e, "moved lines");
}

/* Turns the selection about the middle of its box. */
static void turn_selection(plugin *p, float degrees) {
  br_vec lo, hi;
  if (!box_of(p->segs, p->sel, p->n, &lo, &hi)) return;
  const br_vec c = {(lo.x + hi.x) * .5f, (lo.y + hi.y) * .5f};
  const float ca = cosf(degrees * PI_F / 180.f), sa = sinf(degrees * PI_F / 180.f);
  pending e = begin_edit(p);
  for (int i = 0; i < p->n; ++i)
    for (int k = 0; k < 2 && p->sel[i]; ++k) {
      const br_vec v = end_of(&p->segs[i], k);
      set_end(&p->segs[i], k, (br_vec){c.x + (v.x - c.x) * ca - (v.y - c.y) * sa, c.y + (v.x - c.x) * sa + (v.y - c.y) * ca});
    }
  char what[48];
  snprintf(what, sizeof(what), "turned %.0f degrees", degrees);
  end_edit(p, e, what);
}

/* Left and right swapped about the middle; each line's ends too, so ground stays ground. */
static void mirror_selection(plugin *p) {
  br_vec lo, hi;
  if (!box_of(p->segs, p->sel, p->n, &lo, &hi)) return;
  const float sum = lo.x + hi.x;
  pending e = begin_edit(p);
  for (int i = 0; i < p->n; ++i)
    if (p->sel[i]) p->segs[i] = (seg){sum - p->segs[i].bx, p->segs[i].by, sum - p->segs[i].ax, p->segs[i].ay};
  end_edit(p, e, "mirrored");
}

/* Selects every line joined end to end with the selected ones. */
static void select_joined(plugin *p) {
  for (bool more = true; more;) {
    more = false;
    for (int i = 0; i < p->n; ++i) {
      if (p->sel[i] != 1) continue;
      p->sel[i] = 2; /* its neighbours are looked for once */
      for (int k = 0; k < 2; ++k) {
        const br_vec v = end_of(&p->segs[i], k);
        for (int j = 0; j < p->n; ++j)
          if (!p->sel[j] && (dist(v, end_of(&p->segs[j], 0)) < 1e-4f || dist(v, end_of(&p->segs[j], 1)) < 1e-4f)) p->sel[j] = 1, more = true;
      }
    }
  }
  for (int i = 0; i < p->n; ++i) p->sel[i] = p->sel[i] != 0;
}

/* ---- view and mouse ----------------------------------------------------------------------------- */

static void to_view(const plugin *p, br_vec g, vec2 out) {
  out[0] = g.x - p->origin.x;
  out[1] = p->origin.y - g.y;
}

static void update_mouse(plugin *p) {
  const ImGuiIO *io = igGetIO_Nil();
  float wx = 0.f, wy = 0.f, wx2 = 0.f, wy2 = 0.f;
  p->api->screen_to_world(io->MousePos.x, io->MousePos.y, &wx, &wy);
  p->api->screen_to_world(io->MousePos.x + 100.f, io->MousePos.y, &wx2, &wy2);
  p->px = fabsf(wx2 - wx) / 100.f;
  if (!(p->px > 0.f)) p->px = 0.01f;
  p->mouse = (br_vec){wx + p->origin.x, p->origin.y - wy};
}

static int nearest_seg(const plugin *p, br_vec q) {
  float best = GRAB_PX * p->px;
  int bi = -1;
  for (int i = 0; i < p->n; ++i) {
    const seg *s = &p->segs[i];
    if (fminf(s->ax, s->bx) > q.x + best || fmaxf(s->ax, s->bx) < q.x - best) continue;
    const float d = seg_dist(q, s);
    if (d < best) best = d, bi = i;
  }
  return bi;
}

static bool skipped(const end_ref *ex, int exn, int i, int k) {
  for (int e = 0; e < exn; ++e)
    if (ex[e].seg == i && ex[e].k == k) return true;
  return false;
}

static bool nearest_end(const plugin *p, br_vec q, const end_ref *ex, int exn, bool skip_sel, br_vec *out) {
  float best = GRAB_PX * p->px;
  bool found = false;
  for (int i = 0; i < p->n; ++i) {
    if (skip_sel && p->sel[i]) continue;
    for (int k = 0; k < 2; ++k) {
      const br_vec e = end_of(&p->segs[i], k);
      if (fabsf(e.x - q.x) > best) continue;
      const float d = dist(e, q);
      if (d < best && !skipped(ex, exn, i, k)) best = d, *out = e, found = true;
    }
  }
  return found;
}

/* Every line end at v, into p->ends. */
static int collect_ends(plugin *p, br_vec v) {
  p->ends_n = 0;
  for (int i = 0; i < p->n; ++i)
    for (int k = 0; k < 2; ++k) {
      const br_vec e = end_of(&p->segs[i], k);
      if (fabsf(e.x - v.x) > 1e-5f || fabsf(e.y - v.y) > 1e-5f) continue;
      if (p->ends_n == p->ends_cap) {
        const int cap = p->ends_cap ? p->ends_cap * 2 : 16;
        end_ref *g = (end_ref *)realloc(p->ends, sizeof(end_ref) * (size_t)cap);
        if (!g) return p->ends_n;
        p->ends = g, p->ends_cap = cap;
      }
      p->ends[p->ends_n++] = (end_ref){i, k};
    }
  return p->ends_n;
}

/* q on a nearby line end (snapping), else on the grid; sets the ring when it found an end. */
static br_vec snapped(plugin *p, br_vec q, const end_ref *ex, int exn, bool skip_sel) {
  br_vec e;
  if (p->snap_ends && nearest_end(p, q, ex, exn, skip_sel, &e)) {
    p->ring = true, p->ring_pt = e;
    return e;
  }
  if (p->snap_grid && p->grid > 0.f) return (br_vec){roundf(q.x / p->grid) * p->grid, roundf(q.y / p->grid) * p->grid};
  return q;
}

/* The copied lines, their leftmost point at the mouse. */
static void paste(plugin *p) {
  if (!p->clip_n) return;
  br_vec from = {INFINITY, 0.f};
  for (int i = 0; i < p->clip_n; ++i)
    for (int k = 0; k < 2; ++k)
      if (end_of(&p->clip[i], k).x < from.x) from = end_of(&p->clip[i], k);
  const br_vec to = snapped(p, p->mouse, NULL, 0, false);
  add_copies(p, p->clip, p->clip_n, (br_vec){to.x - from.x, to.y - from.y}, "pasted");
}

/* q turned round `from` to the nearest 15 degrees, keeping its distance. */
static br_vec angle_locked(br_vec from, br_vec q) {
  const float d = dist(from, q);
  const float step = 15.f * PI_F / 180.f;
  const float a = roundf(atan2f(q.y - from.y, q.x - from.x) / step) * step;
  return (br_vec){from.x + d * cosf(a), from.y + d * sinf(a)};
}

static bool near_px(const plugin *p, br_vec a, br_vec b, float px) { return dist(a, b) <= px * p->px; }

/* ---- shapes ------------------------------------------------------------------------------------- */

static int arc_points(const plugin *p, br_vec c, float r, float a0, float sweep, br_vec **out) {
  int n = (int)ceilf(fabsf(sweep) * r / p->piece);
  if (n < 6) n = 6;
  if (n > 2000) n = 2000;
  br_vec *v = (br_vec *)malloc(sizeof(br_vec) * (size_t)(n + 1));
  if (!v) return 0;
  for (int k = 0; k <= n; ++k) {
    const float a = a0 + sweep * (float)k / (float)n;
    v[k] = (br_vec){c.x + r * cosf(a), c.y + r * sinf(a)};
  }
  *out = v;
  return n + 1;
}

static void circle_geom(const plugin *p, br_vec *c, float *r, float *a0) {
  *c = (br_vec){(p->circle_a.x + p->circle_b.x) * 0.5f, (p->circle_a.y + p->circle_b.y) * 0.5f};
  *r = dist(p->circle_a, p->circle_b) * 0.5f;
  *a0 = atan2f(p->circle_a.y - c->y, p->circle_a.x - c->x);
}

/* The quadratic curve from bend_a to bend_b through bend_m (at its middle), in the lines' direction. */
static int bend_points(const plugin *p, br_vec **out) {
  const br_vec a = p->bend_forward ? p->bend_a : p->bend_b, b = p->bend_forward ? p->bend_b : p->bend_a;
  const br_vec c = {2.f * p->bend_m.x - 0.5f * (a.x + b.x), 2.f * p->bend_m.y - 0.5f * (a.y + b.y)};
  int n = (int)ceilf((dist(a, c) + dist(c, b)) / p->piece);
  if (n < 4) n = 4;
  if (n > 1000) n = 1000;
  br_vec *v = (br_vec *)malloc(sizeof(br_vec) * (size_t)(n + 1));
  if (!v) return 0;
  for (int k = 0; k <= n; ++k) {
    const float t = (float)k / (float)n, u = 1.f - t;
    v[k] = (br_vec){u * u * a.x + 2.f * u * t * c.x + t * t * b.x, u * u * a.y + 2.f * u * t * c.y + t * t * b.y};
  }
  v[0] = a, v[n] = b;
  *out = v;
  return n + 1;
}

/* ---- the tools ------------------------------------------------------------------------------------ */

static void add_line(plugin *p, br_vec a, br_vec b) {
  if (dist(a, b) < MIN_LINE) return;
  pending e = begin_edit(p);
  const br_vec two[2] = {a, b};
  add_polyline(p, two, 2);
  end_edit(p, e, b.x > a.x ? "line (ground)" : "line (ceiling)");
}

/* Starts a bend on what is under the mouse: a point where exactly two lines meet, or a line. */
static bool begin_bend(plugin *p, br_vec m) {
  br_vec j;
  if (nearest_end(p, m, NULL, 0, false, &j) && collect_ends(p, j) == 2 && p->ends[0].seg != p->ends[1].seg) {
    const end_ref e1 = p->ends[0], e2 = p->ends[1];
    p->bend_i = e1.seg, p->bend_j = e2.seg;
    p->bend_a = end_of(&p->segs[e1.seg], 1 - e1.k);
    p->bend_b = end_of(&p->segs[e2.seg], 1 - e2.k);
    p->bend_forward = e1.k == 1; /* line 1 runs a -> joint: the curve runs a -> b */
    p->anchor = p->bend_m = j;
    return true;
  }
  const int i = nearest_seg(p, m);
  if (i < 0) return false;
  const seg *s = &p->segs[i];
  const float t = seg_t(m, s);
  p->bend_i = i, p->bend_j = -1;
  p->bend_a = (br_vec){s->ax, s->ay}, p->bend_b = (br_vec){s->bx, s->by};
  p->bend_forward = true;
  p->anchor = p->bend_m = (br_vec){s->ax + (s->bx - s->ax) * t, s->ay + (s->by - s->ay) * t};
  return true;
}

static void commit_bend(plugin *p) {
  br_vec *v = NULL;
  const int count = bend_points(p, &v);
  if (count < 2) return;
  pending e = begin_edit(p);
  uint8_t *mark = (uint8_t *)calloc((size_t)p->n, 1);
  if (mark) {
    mark[p->bend_i] = 1;
    if (p->bend_j >= 0) mark[p->bend_j] = 1;
    remove_marked(p, mark);
    free(mark);
  }
  add_polyline(p, v, count);
  free(v);
  end_edit(p, e, "bend");
}

static void press(plugin *p) {
  const ImGuiIO *io = igGetIO_Nil();
  const br_vec m = p->mouse;
  p->press = m;
  p->drag_moved = false;
  switch (p->tool) {
  case TOOL_DRAW: {
    br_vec q = snapped(p, m, NULL, 0, false);
    if (p->chain && io->KeyShift && !p->ring) q = angle_locked(p->chain_pt, q);
    if (p->chain) {
      if (near_px(p, q, p->chain_pt, 3.f)) { /* the chain's end clicked again: done */
        p->chain = false;
        return;
      }
      add_line(p, p->chain_pt, q);
    }
    p->chain = true;
    p->chain_pt = q;
    return;
  }
  case TOOL_CIRCLE: {
    const br_vec q = snapped(p, m, NULL, 0, false);
    if (p->circle_stage == 0) {
      p->circle_a = q, p->circle_stage = 1;
    } else if (p->circle_stage == 1) {
      if (dist(q, p->circle_a) < MIN_LINE) return;
      p->circle_b = q, p->circle_stage = 2;
      br_vec c;
      float r, a0;
      circle_geom(p, &c, &r, &a0);
      p->circle_last = a0, p->circle_sweep = p->circle_shown = 0.f;
    } else {
      if (fabsf(p->circle_shown) > 1e-3f) {
        br_vec c, *v = NULL;
        float r, a0;
        circle_geom(p, &c, &r, &a0);
        const int count = arc_points(p, c, r, a0, p->circle_shown, &v);
        if (count) {
          pending e = begin_edit(p);
          add_polyline(p, v, count);
          char what[64];
          snprintf(what, sizeof(what), "arc %.0f deg, radius %.3f", fabsf(p->circle_shown) * 180.f / PI_F, r);
          end_edit(p, e, what);
        }
        free(v);
      }
      p->circle_stage = 0;
    }
    return;
  }
  case TOOL_BEND:
    if (begin_bend(p, m)) p->drag = DRAG_BEND;
    return;
  default:
    break;
  }

  /* Select: the start and finish handles, then points, then lines, then empty space */
  if (near_px(p, m, p->start, GRAB_PX)) {
    p->drag = DRAG_START, p->point_new = p->start;
    return;
  }
  if (near_px(p, m, p->finish, GRAB_PX)) {
    p->drag = DRAG_FINISH, p->point_new = p->finish;
    return;
  }
  const bool shift = io->KeyShift;
  br_vec end;
  if (!shift && nearest_end(p, m, NULL, 0, false, &end)) {
    collect_ends(p, end);
    bool in_sel = false;
    for (int e = 0; e < p->ends_n; ++e) in_sel |= p->sel[p->ends[e].seg] != 0;
    if (in_sel && sel_count(p) > 1) { /* a point of a selection: the whole selection, by that point */
      p->drag = DRAG_MOVE, p->anchor = end, p->drag_cur = (br_vec){0.f, 0.f};
    } else {
      p->drag = DRAG_POINT, p->anchor = p->point_new = end;
    }
    return;
  }
  const int hit = nearest_seg(p, m);
  if (hit >= 0 && igIsMouseDoubleClicked_Nil(ImGuiMouseButton_Left)) {
    if (!shift) clear_sel(p);
    p->sel[hit] = 1;
    select_joined(p);
    return;
  }
  if (hit >= 0) {
    if (shift) {
      p->sel[hit] = !p->sel[hit];
      return;
    }
    if (!p->sel[hit]) clear_sel(p), p->sel[hit] = 1;
    const seg *s = &p->segs[hit]; /* the grabbed line's nearer end is what snaps */
    p->anchor = dist(m, (br_vec){s->ax, s->ay}) < dist(m, (br_vec){s->bx, s->by}) ? (br_vec){s->ax, s->ay} : (br_vec){s->bx, s->by};
    p->drag = DRAG_MOVE, p->drag_cur = (br_vec){0.f, 0.f};
    return;
  }
  p->drag = DRAG_BOX, p->drag_cur = m, p->drag_shift = shift;
}

static void motion(plugin *p) {
  const ImGuiIO *io = igGetIO_Nil();
  const br_vec m = p->mouse;
  if (!near_px(p, m, p->press, 3.f)) p->drag_moved = true;
  const br_vec d = {m.x - p->press.x, m.y - p->press.y};
  switch (p->drag) {
  case DRAG_MOVE: {
    const br_vec t = snapped(p, (br_vec){p->anchor.x + d.x, p->anchor.y + d.y}, NULL, 0, true);
    p->drag_cur = (br_vec){t.x - p->anchor.x, t.y - p->anchor.y};
    break;
  }
  case DRAG_POINT: {
    br_vec q = snapped(p, (br_vec){p->anchor.x + d.x, p->anchor.y + d.y}, p->ends, p->ends_n, false);
    if (io->KeyShift && !p->ring && p->ends_n == 1) q = angle_locked(end_of(&p->segs[p->ends[0].seg], 1 - p->ends[0].k), q);
    p->point_new = q;
    break;
  }
  case DRAG_START:
  case DRAG_FINISH:
    p->point_new = snapped(p, m, NULL, 0, false);
    break;
  case DRAG_BEND:
    p->bend_m = (br_vec){p->anchor.x + d.x, p->anchor.y + d.y};
    break;
  case DRAG_BOX:
    p->drag_cur = m;
    break;
  default:
    break;
  }
}

static void release(plugin *p) {
  const int kind = p->drag;
  p->drag = DRAG_NONE;
  switch (kind) {
  case DRAG_MOVE:
    if (p->drag_moved && igGetIO_Nil()->KeyAlt) {
      int count;
      seg *s = selected_segs(p, &count);
      add_copies(p, s, count, p->drag_cur, "copied lines");
      free(s);
    } else if (p->drag_moved && (p->drag_cur.x != 0.f || p->drag_cur.y != 0.f)) {
      pending e = begin_edit(p);
      for (int i = 0; i < p->n; ++i)
        if (p->sel[i]) {
          p->segs[i].ax += p->drag_cur.x, p->segs[i].ay += p->drag_cur.y;
          p->segs[i].bx += p->drag_cur.x, p->segs[i].by += p->drag_cur.y;
        }
      end_edit(p, e, sel_count(p) == 1 ? "moved a line" : "moved lines");
    }
    break;
  case DRAG_POINT:
    if (!p->drag_moved) { /* a click on a point selects the line under it */
      const int hit = nearest_seg(p, p->mouse);
      clear_sel(p);
      if (hit >= 0) p->sel[hit] = 1;
    } else {
      pending e = begin_edit(p);
      for (int i = 0; i < p->ends_n; ++i) set_end(&p->segs[p->ends[i].seg], p->ends[i].k, p->point_new);
      end_edit(p, e, "moved a point");
    }
    break;
  case DRAG_START:
  case DRAG_FINISH:
    if (p->drag_moved) {
      pending e = begin_edit(p);
      if (kind == DRAG_START) p->start = p->point_new;
      else p->finish = p->point_new;
      end_edit(p, e, kind == DRAG_START ? "moved the start" : "moved the finish");
    }
    break;
  case DRAG_BEND:
    if (p->drag_moved) commit_bend(p);
    break;
  case DRAG_BOX: {
    const float x0 = fminf(p->press.x, p->drag_cur.x), x1 = fmaxf(p->press.x, p->drag_cur.x);
    const float y0 = fminf(p->press.y, p->drag_cur.y), y1 = fmaxf(p->press.y, p->drag_cur.y);
    if (!p->drag_shift) clear_sel(p);
    if (p->drag_moved)
      for (int i = 0; i < p->n; ++i)
        if (seg_hits_box(&p->segs[i], x0, y0, x1, y1)) p->sel[i] = 1;
    break;
  }
  default:
    break;
  }
}

static void hover(plugin *p) {
  const br_vec m = p->mouse;
  p->hover_seg = -1;
  switch (p->tool) {
  case TOOL_DRAW:
    (void)snapped(p, m, NULL, 0, false);
    break;
  case TOOL_CIRCLE:
    if (p->circle_stage == 2) {
      br_vec c;
      float r, a0;
      circle_geom(p, &c, &r, &a0);
      const float ang = atan2f(m.y - c.y, m.x - c.x);
      float d = fmodf(ang - p->circle_last + PI_F, 2.f * PI_F);
      if (d < 0.f) d += 2.f * PI_F;
      d -= PI_F; /* the turn since the last frame, so the sweep can pass half way */
      p->circle_sweep = fmaxf(-2.f * PI_F, fminf(2.f * PI_F, p->circle_sweep + d));
      p->circle_last = ang;
      p->circle_shown = p->circle_sweep;
      if (p->snap_ends)
        for (int t = 1; t <= 2; ++t)
          if (fabsf(fabsf(p->circle_sweep) - t * PI_F) < 8.f * PI_F / 180.f) p->circle_shown = copysignf(t * PI_F, p->circle_sweep);
    } else {
      (void)snapped(p, m, NULL, 0, false);
    }
    break;
  case TOOL_BEND: {
    br_vec j;
    if (nearest_end(p, m, NULL, 0, false, &j) && collect_ends(p, j) == 2) p->ring = true, p->ring_pt = j;
    else p->hover_seg = nearest_seg(p, m);
    break;
  }
  default: {
    br_vec e;
    if (near_px(p, m, p->start, GRAB_PX) || near_px(p, m, p->finish, GRAB_PX)) break;
    if (nearest_end(p, m, NULL, 0, false, &e)) p->ring = true, p->ring_pt = e;
    else p->hover_seg = nearest_seg(p, m);
    break;
  }
  }
}

static void claim_keys(plugin *p, bool on) {
  /* the letters after the first ones only with Ctrl: alone some of them drive the bike */
  static const int keys[] = {ImGuiKey_Delete, ImGuiKey_Backspace, ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow, ImGuiKey_DownArrow,
                             ImGuiKey_R, ImGuiKey_M, ImGuiKey_F, ImGuiKey_A, ImGuiKey_C, ImGuiKey_X, ImGuiKey_V, ImGuiKey_D};
  const bool selected = on && sel_count(p) > 0;
  const int count = !on ? 0 : igGetIO_Nil()->KeyCtrl ? 14 : selected ? 9 : 2; /* (the arrows and R, M, F only have a selection to work on) */
  if (count == p->keys_claimed || !p->api->claim_viewport_keys) return;
  p->api->claim_viewport_keys(keys, count);
  p->keys_claimed = count;
}

static void set_tool(plugin *p, int t) {
  if (t == p->tool) return;
  reset_tools(p);
  p->tool = t;
}

static void handle_viewport(plugin *p) {
  const ImGuiIO *io = igGetIO_Nil();
  p->ring = false;
  p->hover_seg = -1;
  const bool busy = p->drag != DRAG_NONE;
  p->mouse_in = p->api->viewport_accepts_input(busy);
  if (!p->mouse_in && !busy) return;

  if (p->mouse_in && !io->WantTextInput && !io->KeyCtrl && !io->KeyAlt) {
    for (int t = 0; t < TOOL_COUNT; ++t)
      if (igIsKeyPressed_Bool(kToolKeys[t], false)) set_tool(p, t);
    if (igIsKeyPressed_Bool(ImGuiKey_Escape, false)) {
      if (p->chain || p->circle_stage || p->drag != DRAG_NONE) reset_tools(p);
      else clear_sel(p);
    }
    if (p->tool == TOOL_DRAW && p->chain && igIsKeyPressed_Bool(ImGuiKey_Backspace, false)) {
      /* the chain's last line: the one that ends where the chain does (just added, so it is selected) */
      int last = -1;
      for (int i = 0; i < p->n && last < 0; ++i)
        if (p->sel[i] && dist(end_of(&p->segs[i], 1), p->chain_pt) < 1e-4f) last = i;
      if (last >= 0) {
        const br_vec back = end_of(&p->segs[last], 0);
        clear_sel(p);
        p->sel[last] = 1;
        delete_selection(p);
        for (int i = 0; i < p->n; ++i) /* the line before it is the next to go */
          if (dist(end_of(&p->segs[i], 1), back) < 1e-4f) {
            p->sel[i] = 1;
            break;
          }
        p->chain_pt = back;
      } else p->chain = false;
    } else if (igIsKeyPressed_Bool(ImGuiKey_Delete, false) || igIsKeyPressed_Bool(ImGuiKey_Backspace, false)) delete_selection(p);
    if (p->drag == DRAG_NONE) {
      const float step = (p->snap_grid && p->grid > 0.f ? p->grid : 0.05f) * (io->KeyShift ? 5.f : 1.f);
      if (igIsKeyPressed_Bool(ImGuiKey_LeftArrow, true)) nudge_selection(p, -step, 0.f);
      if (igIsKeyPressed_Bool(ImGuiKey_RightArrow, true)) nudge_selection(p, step, 0.f);
      if (igIsKeyPressed_Bool(ImGuiKey_UpArrow, true)) nudge_selection(p, 0.f, step);
      if (igIsKeyPressed_Bool(ImGuiKey_DownArrow, true)) nudge_selection(p, 0.f, -step);
      if (igIsKeyPressed_Bool(ImGuiKey_R, true)) turn_selection(p, io->KeyShift ? -15.f : 15.f);
      if (igIsKeyPressed_Bool(ImGuiKey_M, false)) mirror_selection(p);
      if (igIsKeyPressed_Bool(ImGuiKey_F, false)) flip_selection(p);
    }
  }
  if (p->mouse_in && !io->WantTextInput && io->KeyCtrl && !io->KeyAlt && !io->KeyShift && p->drag == DRAG_NONE) {
    if (igIsKeyPressed_Bool(ImGuiKey_A, false) && p->n) reset_tools(p), memset(p->sel, 1, (size_t)p->n);
    if (igIsKeyPressed_Bool(ImGuiKey_C, false)) copy_selection(p);
    if (igIsKeyPressed_Bool(ImGuiKey_X, false)) copy_selection(p), delete_selection(p);
    if (igIsKeyPressed_Bool(ImGuiKey_V, true)) reset_tools(p), paste(p);
    if (igIsKeyPressed_Bool(ImGuiKey_D, true)) duplicate_selection(p);
  }

  /* a right click (not a pan) stops the chain or the circle */
  if (igIsMouseReleased_Nil(ImGuiMouseButton_Right) && io->MouseDragMaxDistanceSqr[ImGuiMouseButton_Right] < 16.f) {
    p->chain = false;
    p->circle_stage = 0;
  }

  if (p->mouse_in && igIsMouseClicked_Bool(ImGuiMouseButton_Left, false)) press(p);
  if (p->drag != DRAG_NONE) motion(p);
  if (p->drag != DRAG_NONE && !igIsMouseDown_Nil(ImGuiMouseButton_Left)) release(p);
  if (p->drag == DRAG_NONE) hover(p);
}

/* ---- drawing -------------------------------------------------------------------------------------- */

static void stroke(plugin *p, const br_vec *v, int count, vec4 col, float w) {
  if (count < 2) return;
  if (count > p->pts_cap) {
    vec2 *g = (vec2 *)realloc(p->pts, sizeof(vec2) * (size_t)count);
    if (!g) return;
    p->pts = g, p->pts_cap = count;
  }
  for (int i = 0; i < count; ++i) to_view(p, v[i], p->pts[i]);
  p->api->draw_stroke_world((const vec2 *)p->pts, (uint32_t)count, col, w);
}

static void line(plugin *p, br_vec a, br_vec b, vec4 col, float w) {
  const br_vec v[2] = {a, b};
  stroke(p, v, 2, col, w);
}

static void ring(plugin *p, br_vec c, float radius_px, vec4 col) {
  br_vec v[17];
  const float r = radius_px * p->px;
  for (int k = 0; k <= 16; ++k) v[k] = (br_vec){c.x + r * cosf(k * PI_F / 8.f), c.y + r * sinf(k * PI_F / 8.f)};
  stroke(p, v, 17, col, 2.f);
}

static void dot(plugin *p, br_vec c, float radius_px, vec4 col) {
  vec2 v;
  to_view(p, c, v);
  p->api->draw_circle_world(v, radius_px * p->px, col);
}

static void seg_line(plugin *p, const seg *s, br_vec off, vec4 col, float w) {
  line(p, (br_vec){s->ax + off.x, s->ay + off.y}, (br_vec){s->bx + off.x, s->by + off.y}, col, w);
}

static void tip_line(br_vec a, br_vec b) {
  const float ang = atan2f(b.y - a.y, b.x - a.x) * 180.f / PI_F;
  igSetTooltip("%.3f long, %.1f deg  %s", dist(a, b), ang, b.x > a.x ? "ground" : b.x < a.x ? "ceiling" : "wall");
}

static void draw(plugin *p) {
  vec4 sel = {1.f, 0.82f, 0.29f, 1.f}, hot = {1.f, 0.9f, 0.5f, 0.75f}, green = {0.3f, 1.f, 0.53f, 1.f};
  vec4 faint = {0.3f, 1.f, 0.53f, 0.4f}, start = {0.25f, 0.95f, 0.35f, 1.f}, white = {1.f, 1.f, 1.f, 1.f};
  const br_vec zero = {0.f, 0.f};

  const bool moving = p->drag == DRAG_MOVE && p->drag_moved;
  for (int i = 0; i < p->n; ++i)
    if (p->sel[i]) {
      if (moving && igGetIO_Nil()->KeyAlt) seg_line(p, &p->segs[i], zero, hot, 3.f); /* the original stays */
      seg_line(p, &p->segs[i], moving ? p->drag_cur : zero, sel, 3.f);
    }
  if (p->hover_seg >= 0 && p->hover_seg < p->n) seg_line(p, &p->segs[p->hover_seg], zero, p->tool == TOOL_BEND ? faint : hot, 3.f);

  /* start and finish handles */
  const br_vec s = p->drag == DRAG_START && p->drag_moved ? p->point_new : p->start;
  const br_vec f = p->drag == DRAG_FINISH && p->drag_moved ? p->point_new : p->finish;
  dot(p, s, 6.f, start);
  const float h = 30.f * p->px;
  line(p, f, (br_vec){f.x, f.y + h}, white, 2.f);
  line(p, f, (br_vec){f.x + h, f.y}, white, 2.f);
  dot(p, f, 4.f, white);

  if (!p->mouse_in && p->drag == DRAG_NONE) return;
  const ImGuiIO *io = igGetIO_Nil();
  const br_vec m = p->mouse;

  switch (p->drag) {
  case DRAG_POINT:
    if (p->drag_moved) {
      for (int e = 0; e < p->ends_n; ++e) line(p, p->point_new, end_of(&p->segs[p->ends[e].seg], 1 - p->ends[e].k), sel, 3.f);
      if (p->ends_n == 1) tip_line(end_of(&p->segs[p->ends[0].seg], 1 - p->ends[0].k), p->point_new);
    }
    break;
  case DRAG_MOVE:
    if (p->drag_moved) igSetTooltip("moved %.3f, %.3f", p->drag_cur.x, p->drag_cur.y);
    break;
  case DRAG_BEND: {
    br_vec *v = NULL;
    const int count = bend_points(p, &v);
    if (count) stroke(p, v, count, green, 2.5f);
    free(v);
    dot(p, p->bend_m, 4.f, green);
    break;
  }
  case DRAG_BOX: {
    const br_vec v[5] = {p->press, {p->drag_cur.x, p->press.y}, p->drag_cur, {p->press.x, p->drag_cur.y}, p->press};
    stroke(p, v, 5, hot, 1.f);
    break;
  }
  default:
    break;
  }

  if (p->tool == TOOL_DRAW && p->chain) {
    br_vec q = p->ring ? p->ring_pt : snapped(p, m, NULL, 0, false);
    if (io->KeyShift && !p->ring) q = angle_locked(p->chain_pt, q);
    line(p, p->chain_pt, q, green, 2.f);
    tip_line(p->chain_pt, q);
  }
  if (p->tool == TOOL_CIRCLE && p->circle_stage == 1) {
    const br_vec q = p->ring ? p->ring_pt : snapped(p, m, NULL, 0, false);
    const br_vec c = {(p->circle_a.x + q.x) * 0.5f, (p->circle_a.y + q.y) * 0.5f};
    br_vec *v = NULL;
    const int count = arc_points(p, c, dist(q, p->circle_a) * 0.5f, 0.f, 2.f * PI_F, &v);
    if (count) stroke(p, v, count, faint, 1.5f);
    free(v);
    line(p, p->circle_a, q, faint, 1.5f);
    igSetTooltip("radius %.3f", dist(q, p->circle_a) * 0.5f);
  } else if (p->tool == TOOL_CIRCLE && p->circle_stage == 2) {
    br_vec c, *v = NULL;
    float r, a0;
    circle_geom(p, &c, &r, &a0);
    int count = arc_points(p, c, r, 0.f, 2.f * PI_F, &v);
    if (count) stroke(p, v, count, faint, 1.f);
    free(v);
    v = NULL;
    count = arc_points(p, c, r, a0, p->circle_shown, &v);
    if (count) stroke(p, v, count, green, 2.5f);
    free(v);
    igSetTooltip("%.0f deg, radius %.3f", fabsf(p->circle_shown) * 180.f / PI_F, r);
  }
  if (p->ring) ring(p, p->ring_pt, 7.f, green);
}

/* ---- saving ---------------------------------------------------------------------------------------- */

static void save_done(void *user, const char *path) {
  plugin *p = (plugin *)user;
  if (!path) return;
  size_t size;
  uint8_t *b = track_bytes(p, &size);
  if (!b) return;
  FILE *fp = fopen(path, "wb");
  bool ok = fp && fwrite(b, 1, size, fp) == size;
  if (fp && fclose(fp) != 0) ok = false;
  set_status(p, ok ? "Saved %s" : "Could not write %s", path);
  free(b);
}

static void save_brtrack(plugin *p) {
  char name[96];
  snprintf(name, sizeof(name), "%s.brtrack", p->lvl && p->lvl->name[0] ? p->lvl->name : "track");
  for (char *c = name; *c; ++c)
    if (strchr("\\/:*?\"<>|", *c)) *c = '_';
  if (!p->api->save_file_dialog("Bike Race track", "brtrack", name, save_done, p)) set_status(p, "Could not open the save dialog.");
}

/* ---- uploading -------------------------------------------------------------------------------------- */

static void upload_ui(plugin *p) {
  char text[256];
  const int state = p->uploading ? p->upload_poll(text, sizeof(text)) : 0;
  if (state == 2) {
    igSetClipboardText(text);
    set_status(p, "Uploaded as %s (copied)", text);
  } else if (state == -1) set_status(p, "%s", text);
  if (state != 1) p->uploading = false;

  igBeginDisabled(!p->upload || p->uploading);
  if (igButton(p->uploading ? "Uploading...##upload" : "Upload##upload", (ImVec2){0, 0})) {
    p->upload_time = p->best_time();
    igOpenPopup_Str("upload", 0);
  }
  igEndDisabled();
  if (igIsItemHovered(0)) igSetTooltip("Put the level on breaddev's server, to play it by its code.");
  if (!igBeginPopup("upload", 0)) return;
  const char *code = p->uploaded_code();
  const char *problem = p->n == 0 ? "The level is empty."
                        : p->start.x > p->finish.x && p->start.y > p->finish.y ? "The start is in the finish."
                        : !(p->upload_time > 0.f) ? "Finish the level in the timeline first." : NULL;
  if (problem) igTextColored((ImVec4){1.f, 0.5f, 0.3f, 1.f}, "%s", problem);
  else {
    igText("Best time %.3f", p->upload_time);
    if (igIsItemHovered(0))
      igSetTooltip("The fastest finished run in the timeline. Gold star: %.3f%s", p->upload_time * 1.03f,
                   p->n > 3000 ? "\nOver 3000 lines: the level may run slowly on phones." : "");
    int as = -1;
    char label[48];
    snprintf(label, sizeof(label), "Overwrite %s", code);
    if (code[0] && igButton(label, (ImVec2){0, 0})) as = 1;
    if (code[0]) igSameLine(0.f, -1.f);
    if (igButton("Save as new", (ImVec2){0, 0})) as = 0;
    if (as >= 0) {
      p->uploading = p->upload(p->lvl, p->upload_time, as == 1);
      set_status(p, "%s", p->uploading ? "" : "Could not start the upload.");
      igCloseCurrentPopup();
    }
  }
  igEndPopup();
}

/* ---- window ----------------------------------------------------------------------------------------- */

static void window(plugin *p) {
  if (!p->show_window) return;
  igSetNextWindowSize((ImVec2){360.f, 0.f}, ImGuiCond_FirstUseEver);
  if (!igBegin(TE_NAME, &p->show_window, ImGuiWindowFlags_None)) {
    igEnd();
    return;
  }
  if (!p->lvl) {
    igTextDisabled("Open a Bike Race level to edit it.");
    igEnd();
    return;
  }
  if (igCheckbox("Edit track", &p->edit)) reset_tools(p);
  if (igIsItemHovered(0)) igSetTooltip("Off: the viewport's mouse and keys are the editor's as usual.");
  if (!p->set_track) {
    igSameLine(0.f, -1.f);
    igTextColored((ImVec4){1.f, 0.5f, 0.3f, 1.f}, "Bike Race module too old: rebuild it");
  }

  igBeginDisabled(!p->edit);
  for (int t = 0; t < TOOL_COUNT; ++t) {
    if (t) igSameLine(0.f, 4.f);
    const bool on = p->tool == t;
    if (on) igPushStyleColor_Vec4(ImGuiCol_Button, (ImVec4){0.26f, 0.59f, 0.98f, 0.9f});
    if (igButton(kToolNames[t], (ImVec2){80.f, 28.f})) set_tool(p, t);
    if (on) igPopStyleColor(1);
    if (igIsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) igSetTooltip("%s", kToolHelp[t]);
  }

  igCheckbox("Snap to points", &p->snap_ends);
  igSameLine(0.f, -1.f);
  igCheckbox("Grid", &p->snap_grid);
  if (p->snap_grid) {
    igSameLine(0.f, -1.f);
    igSetNextItemWidth(60.f);
    igDragFloat("##grid", &p->grid, 0.01f, 0.01f, 10.f, "%.2f", 0);
  }
  igSetNextItemWidth(120.f);
  igSliderFloat("Curve step", &p->piece, 0.03f, 0.5f, "%.2f", ImGuiSliderFlags_Logarithmic);
  if (igIsItemHovered(0)) igSetTooltip("Length of the small lines bends and circles are made of: smaller is smoother.");

  const int sc = sel_count(p);
  igBeginDisabled(sc == 0);
  if (igButton("Delete", (ImVec2){0, 0})) delete_selection(p);
  igSameLine(0.f, -1.f);
  if (igButton("Flip", (ImVec2){0, 0})) flip_selection(p);
  if (igIsItemHovered(0)) igSetTooltip("Reverse the selected lines: ground becomes ceiling and back. (F)");
  igSameLine(0.f, -1.f);
  if (igButton("Mirror", (ImVec2){0, 0})) mirror_selection(p);
  if (igIsItemHovered(0)) igSetTooltip("Swap left and right. (M)");
  igSameLine(0.f, -1.f);
  if (igButton("Duplicate", (ImVec2){0, 0})) duplicate_selection(p);
  if (igIsItemHovered(0)) igSetTooltip("Ctrl+D, or drag with Alt.");
  igEndDisabled();
  if (sc) igTextDisabled("%d of %d lines selected", sc, p->n);
  else igTextDisabled("%d lines", p->n);

  /* The start and finish by number (they can also be dragged with Select). A drag moves them live and
   * becomes one undo step when it ends. */
  static pending field_edit;
  static int field_active = -1; /* which field a change is in progress on */
  br_vec pos[2] = {p->start, p->finish};
  static const char *const pos_names[2] = {"Start", "Finish"};
  for (int k = 0; k < 2; ++k) {
    igSetNextItemWidth(160.f);
    if (igDragFloat2(pos_names[k], &pos[k].x, 0.05f, -100000.f, 100000.f, "%.2f", 0)) {
      if (field_active != k) field_edit = begin_edit(p), field_active = k;
      if (k == 0) p->start = pos[k];
      else p->finish = pos[k];
      size_t size;
      uint8_t *b = track_bytes(p, &size);
      if (b) put_level(p, b, size);
      free(b);
    }
    if (field_active == k && igIsItemDeactivated()) {
      end_edit(p, field_edit, k == 0 ? "moved the start" : "moved the finish");
      field_active = -1;
    }
  }
  igEndDisabled();

  if (igButton("Save BRTrack", (ImVec2){0, 0})) save_brtrack(p);
  if (igIsItemHovered(0)) igSetTooltip("Write the track as it is now to a .brtrack file. (Saving the project keeps it too.)");
  igSameLine(0.f, -1.f);
  upload_ui(p);
  if (p->status[0]) igTextDisabled("%s", p->status);
  igEnd();
}

/* ---- plugin entry points --------------------------------------------------------------------------- */

FT_PLUGIN_ABI_EXPORT()

FT_API const char *plugin_game_id(void) { return "bikerace"; }

FT_API void *plugin_init(tas_context_t *context, const tas_api_t *api) {
  plugin *p = (plugin *)calloc(1, sizeof(plugin));
  if (!p) return NULL;
  p->ctx = context;
  p->api = api;
  p->show_window = true;
  p->snap_ends = true;
  p->grid = 0.5f;
  p->piece = 0.1f;
  p->tool = TOOL_SELECT;
  p->hover_seg = -1;
  return p;
}

FT_API void plugin_update(void *data) {
  plugin *p = (plugin *)data;
  if (!p || p->ctx->is_headless) return;
  igSetCurrentContext(p->ctx->imgui_context);

  if (igBeginMainMenuBar()) {
    if (igBeginMenu("Track Editor", true)) {
      igMenuItem_BoolPtr("Show window", NULL, &p->show_window, true);
      if (igMenuItem_BoolPtr("Edit track", NULL, &p->edit, p->lvl != NULL)) reset_tools(p);
      igEndMenu();
    }
    igEndMainMenuBar();
  }

  attach(p);
  const bool active = p->edit && p->lvl;
  claim_keys(p, active);
  if (active) {
    update_mouse(p);
    handle_viewport(p);
    draw(p);
  } else {
    p->mouse_in = false;
  }
  if (p->ctx->ui_visible) window(p);
}

FT_API void plugin_shutdown(void *data) {
  plugin *p = (plugin *)data;
  if (!p) return;
  claim_keys(p, false);
  free(p->segs);
  free(p->sel);
  free(p->ends);
  free(p->pts);
  free(p->clip);
  free(p);
}
