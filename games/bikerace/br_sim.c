// Bike Race implementation by spooklol
/* Bike Race physics simulation. See br_sim.h and README.md. */
#include "br_sim.h"

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/* ---- bikes ------------------------------------------------------------------ */

/* One entry per bike whose physics differ. Bikes that only look different share an entry
 * (listed in `also`). Columns: top speed, power, brake, lean gain, front x, rear x, gravity y,
 * then unbreakable (no crash check), body collides (rider point touches the ground),
 * reverse (brake drives backwards), all-wheel (front wheel drives when the rear is airborne). */
#define BIKE(ID, NAME, TOP, POW, BRK, LEAN, FX, RX, GY, UNB, BODY, REV, AWD) \
  {.id = ID, .name = NAME, .top_speed = TOP, .power = POW, .brake = BRK, .lean_gain = LEAN, .wheel_torque = 2000.0f, \
   .front_x = FX, .rear_x = RX, .gravity = {0.0f, GY}, .level_mult = 1.0f, .unbreakable = UNB, .body_collides = BODY, \
   .reverse = REV, .all_wheel = AWD, .game_type = -1}

static const br_bike_params kBikes[] = {
    /* Regular; also Ninja, Cop, Retro, Bronze, Silver, Gold, Girl, Spam, Halloween, Thanksgiving, Easter,
     * the plain World Cup bikes, Super Bowl, the duel bikes, Valentines, Rainbow, Moon, Black Friday */
    BIKE("regular", "Regular", 44.0f, 16.0f, 12.0f, 1.0f, 0.17f, -0.2f, -4.0f, false, false, false, false),
    BIKE("super", "Super", 132.0f, 32.0f, 12.0f, 1.0f, 0.17f, -0.2f, -6.0f, true, true, false, false),
    BIKE("kids", "Kids", 44.0f, 16.0f, 12.0f, 1.0f, 0.17f, -0.2f, -3.0f, true, true, false, false),
    BIKE("ghost", "Ghost", 44.0f, 16.0f, 12.0f, 1.0f, 0.17f, -0.2f, -4.0f, true, false, false, false),
    BIKE("zombie", "Zombie", 44.0f, 16.0f, 12.0f, 1.0f, 0.17f, -0.2f, -4.0f, true, true, false, false),
    /* also July Fourth */
    BIKE("acrobatic", "Acrobatic", 44.0f, 16.0f, 12.0f, 1.5f, 0.17f, -0.2f, -4.0f, false, false, false, false),
    /* also Army */
    BIKE("beat", "Beat (long)", 44.0f, 16.0f, 12.0f, 1.0f, 0.25f, -0.285f, -4.0f, false, false, false, false),
    BIKE("ultra", "Ultra", 154.0f, 40.0f, 24.0f, 2.0f, 0.25f, -0.285f, -6.0f, true, false, false, false),
    BIKE("santa", "Santa (reverse)", 44.0f, 16.0f, 12.0f, 1.0f, 0.17f, -0.2f, -4.0f, false, false, true, false),
    BIKE("santa_hog", "Santa Hog", 44.0f, 16.0f, 12.0f, 1.5f, 0.25f, -0.285f, -4.0f, false, false, true, false),
    BIKE("wc_usa", "World Cup USA", 132.0f, 32.0f, 24.0f, 1.0f, 0.17f, -0.2f, -5.8f, false, false, false, false),
    BIKE("wc_england", "World Cup England", 96.8f, 25.6f, 19.2f, 1.0f, 0.17f, -0.2f, -5.0f, false, false, false, false),
    BIKE("wc_australia", "World Cup Australia", 52.800003f, 17.6f, 13.200001f, 1.0f, 0.17f, -0.2f, -4.2f, false, false, false, false),
    BIKE("wc_brazil", "World Cup Brazil", 57.199997f, 20.8f, 15.599999f, 1.0f, 0.17f, -0.2f, -4.5f, false, false, false, false),
    BIKE("wc_italy", "World Cup Italy", 61.6f, 19.2f, 14.400001f, 1.0f, 0.17f, -0.2f, -4.3f, false, false, false, false),
    /* brake 24 since 8.33.0 (before, 12 unless the remote brake-parity setting was on) */
    BIKE("doorbuster", "Doorbuster", 132.0f, 32.0f, 24.0f, 1.0f, 0.17f, -0.2f, -6.0f, false, false, false, false),
    BIKE("black_thunder", "Black Thunder", 154.0f, 40.0f, 24.0f, 2.0f, 0.17f, -0.2f, -6.0f, true, false, false, false),
};
#undef BIKE

/* Bikes imported from the user's APK, when there are any; otherwise the table above. */
static br_bike_params *g_bikes;
static int32_t g_bike_n;

static char *dup_str(const char *s) {
  const size_t n = strlen(s ? s : "") + 1;
  char *d = (char *)malloc(n);
  if (d) memcpy(d, s ? s : "", n);
  return d;
}

static void bikes_free(void) {
  for (int32_t i = 0; i < g_bike_n; ++i) {
    free((char *)g_bikes[i].id);
    free((char *)g_bikes[i].name);
  }
  free(g_bikes);
  g_bikes = NULL;
  g_bike_n = 0;
}

void br_bikes_set(const br_bike_params *bikes, int32_t count) {
  bikes_free();
  if (!bikes || count <= 0) return;
  g_bikes = (br_bike_params *)calloc((size_t)count, sizeof(*g_bikes));
  if (!g_bikes) return;
  for (int32_t i = 0; i < count; ++i) {
    g_bikes[i] = bikes[i];
    g_bikes[i].id = dup_str(bikes[i].id);
    g_bikes[i].name = dup_str(bikes[i].name);
  }
  g_bike_n = count;
}

bool br_bikes_imported(void) { return g_bike_n > 0; }

int32_t br_bike_count(void) { return g_bike_n > 0 ? g_bike_n : (int32_t)(sizeof(kBikes) / sizeof(kBikes[0])); }

/* ---- custom bikes -------------------------------------------------------------- */

typedef struct custom_slot {
  br_bike_params params; /* id and name point at the fields below */
  char id[32], name[96];
} custom_slot;

static custom_slot g_custom[BR_MAX_CUSTOM];
static int32_t g_custom_n;

static const br_bike_tuning kDefaultTune = {1.0f, 1.0f, 1.0f, 1600.0f, 40.0f, 4900.0f, 112.0f, 0.1f, 0.32f, 0.05f, 0.38f, 0.2f};

void br_bike_tuning_default(br_bike_tuning *out) { *out = kDefaultTune; }

static void custom_fix_strings(int32_t k) {
  g_custom[k].params.id = g_custom[k].id;
  g_custom[k].params.name = g_custom[k].name;
}

const char *br_ability_name(uint8_t ability) {
  switch (ability) {
  case BR_ABILITY_NONE: return "none";
  case BR_ABILITY_PHASE: return "phase";
  case BR_ABILITY_MAGNET: return "magnet";
  case BR_ABILITY_MONSTER: return "monster";
  case BR_ABILITY_PLANE: return "plane";
  case BR_ABILITY_PHASE_MONSTER_PLANE: return "phase monster plane";
  case BR_ABILITY_PHASE_MAGNET_PLANE: return "phase magnet plane";
  default: return "unknown";
  }
}

bool br_ability_uses_input(uint8_t ability) { return ability != BR_ABILITY_NONE && ability != BR_ABILITY_PLANE && ability < BR_ABILITY_COUNT; }
bool br_ability_uses_input2(uint8_t ability) {
  return ability == BR_ABILITY_PHASE_MONSTER_PLANE || ability == BR_ABILITY_PHASE_MAGNET_PLANE;
}
bool br_ability_phases(uint8_t ability) {
  return ability == BR_ABILITY_PHASE || ability == BR_ABILITY_PHASE_MONSTER_PLANE || ability == BR_ABILITY_PHASE_MAGNET_PLANE;
}
bool br_ability_monster(uint8_t ability) { return ability == BR_ABILITY_MONSTER || ability == BR_ABILITY_PHASE_MONSTER_PLANE; }
bool br_ability_plane(uint8_t ability) {
  return ability == BR_ABILITY_PLANE || ability == BR_ABILITY_PHASE_MONSTER_PLANE || ability == BR_ABILITY_PHASE_MAGNET_PLANE;
}
bool br_ability_magnet(uint8_t ability) { return ability == BR_ABILITY_MAGNET || ability == BR_ABILITY_PHASE_MAGNET_PLANE; }

/* The plane's own frame: small wheels, landing gear, the crash point at the helmet. The Phase Monster Plane
 * bike has the monster's frame instead. */
static bool plane_frame(uint8_t ability) { return br_ability_plane(ability) && !br_ability_monster(ability); }

/* The input that works the magnet: its own ability input, or the second one when the ability input phases. */
static bool magnet_input(const br_bike_params *p, const br_input *in) {
  return p->ability == BR_ABILITY_PHASE_MAGNET_PLANE ? in->ability2 : in->ability;
}

/* The input that works the monster's suspension: its own ability input, or the second one when the ability
 * input phases (the Phase Monster Plane bike). */
static bool monster_input(const br_bike_params *p, const br_input *in) {
  return p->ability == BR_ABILITY_PHASE_MONSTER_PLANE ? in->ability2 : in->ability;
}

/* A fixed slot: Regular's stats changed as `p` says (only the fields it sets that differ from zero matter). */
static void custom_fixed(int32_t k, const br_bike_params *p, const char *id, const char *name) {
  g_custom[k].params = *p;
  g_custom[k].params.tune = kDefaultTune;
  snprintf(g_custom[k].id, sizeof(g_custom[k].id), "%s", id);
  snprintf(g_custom[k].name, sizeof(g_custom[k].name), "%s", name);
  custom_fix_strings(k);
}

void br_custom_reset(void) {
  memset(g_custom, 0, sizeof(g_custom));
  /* The phase test bike: the Ghost bike's stats (it never crashes) with Regular's art, plus the phase
   * ability and the Acrobatic bike's lean (1.5). */
  br_bike_params b = kBikes[0];
  for (size_t i = 0; i < sizeof(kBikes) / sizeof(kBikes[0]); ++i)
    if (strcmp(kBikes[i].id, "ghost") == 0) b = kBikes[i];
  b.ability = BR_ABILITY_PHASE;
  b.lean_gain = 1.5f;
  custom_fixed(0, &b, "phase_test@custom", "Phase (test)");
  /* The Bike Race Offline mod's ability bikes, with the stats its MaxBikes.plusPhysics gives them (Regular's
   * 44/16/12, gravity -4, never unbreakable); their wheels, frame and abilities are in the physics below. */
  b = kBikes[0];
  b.ability = BR_ABILITY_MAGNET; /* bike 85: all-wheel drive */
  b.all_wheel = true;
  custom_fixed(1, &b, "magnet@offline", "Magnet Bike");
  b = kBikes[0];
  b.ability = BR_ABILITY_MONSTER; /* bike 88: long, lean 1.5, all-wheel drive */
  b.front_x = 0.39f;
  b.rear_x = -0.145f;
  b.lean_gain = 1.5f;
  b.all_wheel = true;
  custom_fixed(2, &b, "monster@offline", "Monster Bike");
  b = kBikes[0];
  b.ability = BR_ABILITY_PLANE; /* bike 89: top speed 132 (its ENGINE_POWER) */
  b.top_speed = 132.0f;
  custom_fixed(3, &b, "plane@offline", "Plane Bike");
  /* All three in one (an experiment): the monster's stats, frame and wheels, the plane's top speed and wings.
   * W phases, S jumps; it crashes as the monster does, but never while phasing. */
  b = kBikes[0];
  b.ability = BR_ABILITY_PHASE_MONSTER_PLANE;
  b.front_x = 0.39f;
  b.rear_x = -0.145f;
  b.lean_gain = 1.5f;
  b.all_wheel = true;
  b.top_speed = 132.0f;
  custom_fixed(4, &b, "phase_monster_plane@custom", "Phase Monster Plane Bike");
  /* And with the magnet instead (an experiment): the plane's frame, wheels, wings and top speed, the magnet's
   * all-wheel drive. W phases, S switches the magnet; it crashes at the helmet as the plane does. */
  b = kBikes[0];
  b.ability = BR_ABILITY_PHASE_MAGNET_PLANE;
  b.all_wheel = true;
  b.top_speed = 132.0f;
  custom_fixed(5, &b, "phase_magnet_plane@custom", "Phase Magnet Plane Bike");
  g_custom_n = BR_CUSTOM_FIXED;
}

static void custom_ready(void) {
  if (g_custom_n == 0) br_custom_reset();
}

int32_t br_custom_count(void) {
  custom_ready();
  return g_custom_n;
}

br_bike_params *br_custom_get(int32_t k) {
  custom_ready();
  return k >= 0 && k < g_custom_n ? &g_custom[k].params : NULL;
}

int32_t br_custom_add(const br_bike_params *bike, const char *name) {
  custom_ready();
  if (!bike || g_custom_n >= BR_MAX_CUSTOM) return -1;
  const int32_t k = g_custom_n++;
  g_custom[k].params = *bike;
  snprintf(g_custom[k].id, sizeof(g_custom[k].id), "custom_%d@custom", k);
  snprintf(g_custom[k].name, sizeof(g_custom[k].name), "%s", name && *name ? name : "Custom bike");
  custom_fix_strings(k);
  return k;
}

void br_custom_set_name(int32_t k, const char *name) {
  custom_ready();
  if (k < BR_CUSTOM_FIXED || k >= g_custom_n) return;
  snprintf(g_custom[k].name, sizeof(g_custom[k].name), "%s", name && *name ? name : "Custom bike");
}

void br_custom_remove(int32_t k) {
  custom_ready();
  if (k < BR_CUSTOM_FIXED || k >= g_custom_n) return;
  memmove(&g_custom[k], &g_custom[k + 1], sizeof(g_custom[0]) * (size_t)(g_custom_n - k - 1));
  --g_custom_n;
  for (int32_t i = k; i < g_custom_n; ++i) custom_fix_strings(i);
}

const br_bike_params *br_bike_get(int32_t index) {
  if (index >= BR_CUSTOM_INDEX) {
    custom_ready();
    if (index - BR_CUSTOM_INDEX < g_custom_n) return &g_custom[index - BR_CUSTOM_INDEX].params;
    index = 0;
  }
  if (index < 0 || index >= br_bike_count()) index = 0;
  return g_bikes ? &g_bikes[index] : &kBikes[index];
}

/* ---- float vector helpers ----------------------------------------------------
 * Each helper performs exactly the float operations the behaviour description
 * lists, in that order. Keep them that way: reordering changes rounding. */

static br_vec v_add(br_vec a, br_vec b) { return (br_vec){a.x + b.x, a.y + b.y}; }
static br_vec v_sub(br_vec a, br_vec b) { return (br_vec){a.x - b.x, a.y - b.y}; }
static br_vec v_scale(br_vec a, float s) { return (br_vec){a.x * s, a.y * s}; }
static br_vec v_div(br_vec a, float s) { return (br_vec){a.x / s, a.y / s}; }
static float v_dot(br_vec a, br_vec b) { return (a.y * b.y) + (a.x * b.x); }
static float v_cross(br_vec a, br_vec b) { return (a.x * b.y) - (a.y * b.x); }

static float v_len_sq(br_vec a) {
  if (a.x == 0.0f && a.y == 0.0f) return 0.0f;
  return (a.y * a.y) + (a.x * a.x);
}

static float v_len(br_vec a) {
  if (a.x == 0.0f && a.y == 0.0f) return 0.0f;
  return sqrtf((a.y * a.y) + (a.x * a.x));
}

static br_vec v_normalized(br_vec a) {
  const float len = v_len(a);
  return len != 0.0f ? v_div(a, len) : a;
}

/* Component of v along dir. */
static br_vec v_project(br_vec v, br_vec dir) {
  const br_vec unit = v_normalized(dir);
  return v_scale(unit, v_dot(v, unit));
}

/* Signed area test: which side of the line a->b the point p lies on. */
static float orient(br_vec p, br_vec a, br_vec b) { return v_cross(v_sub(a, p), v_sub(b, a)); }

static bool segments_cross(br_vec a, br_vec b, br_vec c, br_vec d) {
  if (orient(a, b, d) * orient(a, b, c) <= 0.0f) return orient(c, d, b) * orient(c, d, a) <= 0.0f;
  return false;
}

static br_vec closest_point(br_vec p, br_vec a, br_vec b) {
  const br_vec edge = v_sub(b, a);
  const float past_end = v_dot(edge, v_sub(p, b));
  const br_vec from_a = v_sub(p, a);
  if (v_dot(edge, from_a) * past_end < 0.0f) return v_add(v_project(from_a, edge), a);
  return past_end > 0.0f ? b : a;
}

/* Android RectF.contains semantics on a segment's box grown by `margin`. */
static bool seg_box_contains(const br_seg *s, float margin, br_vec p) {
  float left, right, top, bottom;
  if (s->a.x < s->b.x) {
    left = s->a.x - margin;
    right = s->b.x + margin;
  } else {
    left = s->b.x - margin;
    right = s->a.x + margin;
  }
  if (s->a.y < s->b.y) {
    top = s->a.y - margin;
    bottom = s->b.y + margin;
  } else {
    top = s->b.y - margin;
    bottom = s->a.y + margin;
  }
  return left < right && top < bottom && p.x >= left && p.x < right && p.y >= top && p.y < bottom;
}

/* 90 degree rotation as the game performs it: cos/sin of the float constant
 * 1.5707964 evaluated in double and rounded, so cos is a tiny negative number
 * rather than zero. */
static float g_rot_cos, g_rot_sin;
static bool g_rot_ready;

static br_vec rotate_quarter(br_vec v) {
  if (!g_rot_ready) {
    g_rot_cos = (float)cos((double)1.5707964f);
    g_rot_sin = (float)sin((double)1.5707964f);
    g_rot_ready = true;
  }
  return (br_vec){(v.x * g_rot_cos) - (v.y * g_rot_sin), (v.y * g_rot_cos) + (v.x * g_rot_sin)};
}

/* ---- springs ----------------------------------------------------------------- */

typedef struct spring {
  float stiffness, damping, rest;
} spring;

/* Force the spring exerts on b (a feels the opposite). */
static br_vec spring_force(const spring *s, br_vec a_pos, br_vec a_vel, br_vec b_pos, br_vec b_vel) {
  const br_vec delta = v_sub(b_pos, a_pos);
  const float ratio = s->rest / v_len(delta);
  const br_vec stretch = v_sub(delta, v_scale(delta, ratio));
  const br_vec elastic = v_scale(stretch, -s->stiffness);
  const br_vec closing = v_project(v_sub(b_vel, a_vel), delta);
  return v_add(elastic, v_scale(closing, -s->damping));
}

static void spring_apply(const spring *s, br_mass *a, br_mass *b, float dt) {
  br_vec force = spring_force(s, a->pos, a->vel, b->pos, b->vel);
  b->vel = v_add(b->vel, v_scale(v_div(force, b->mass), dt));
  force = v_scale(force, -1.0f);
  a->vel = v_add(a->vel, v_scale(v_div(force, a->mass), dt));
}

/* The game's constants, or a tuned bike's own (kDefaultTune holds the game's, so the untuned path does
 * exactly the game's float operations). */
static const br_bike_tuning *tune_of(const br_bike_params *p) { return p->tuned ? &p->tune : &kDefaultTune; }

/* (double)0.32f is the game's 0.3199999928474426, so the default height gives the game's rest length. */
static float rest_to_rider(float wheel_x, float rider_height) {
  const double sum = ((double)wheel_x * (double)wheel_x) + ((double)rider_height * (double)rider_height);
  return (float)sqrt((double)(float)sum);
}

/* ---- the offline mod's frames (MaxWheels, MaxMonsterBike, MaxPlaneBike) ---------------------------
 * The monster rides 0.15 wheels with the axles 0.42 under the rider (spawned 0.47 up) and soft rider springs
 * (235 / 9, rest 0.085 shorter); the plane a 0.078 rear wheel and a 0.052 front tire, axles 0.342 down. */
#define MONSTER_WHEEL 0.15f
#define PLANE_REAR_WHEEL 0.078f
#define PLANE_FRONT_WHEEL 0.052f

float br_bike_wheel_radius(const br_bike_params *p, bool front) {
  if (br_ability_monster(p->ability)) return MONSTER_WHEEL;
  if (plane_frame(p->ability)) return front ? PLANE_FRONT_WHEEL : PLANE_REAR_WHEEL;
  return p->tuned ? p->tune.wheel_radius : 0.1f;
}

/* The rider springs' axle height (MaxWheels.axleOffset of 0.32). */
static float rider_axle_height(const br_bike_params *p, const br_bike_tuning *t) {
  if (br_ability_monster(p->ability)) return 0.42f;
  if (plane_frame(p->ability)) return 0.32f + 0.022f;
  return t->rider_height;
}

/* Java's Math.min / Math.max for floats: NaN wins, and -0 is below 0. */
static float jmin(float a, float b) {
  if (a != a) return a;
  if (b != b) return b;
  if (a == 0.0f && b == 0.0f) return signbit(a) ? a : b;
  return a <= b ? a : b;
}
static float jmax(float a, float b) {
  if (a != a) return a;
  if (b != b) return b;
  if (a == 0.0f && b == 0.0f) return signbit(a) ? b : a;
  return a >= b ? a : b;
}
static float jclamp(float x, float lo, float hi) { return jmax(lo, jmin(hi, x)); }
/* MaxPlaneBike.smooth: smoothstep of x from a to b. */
static float jsmooth(float a, float b, float x) {
  const float t = jclamp((x - a) / (b - a), 0.0f, 1.0f);
  return t * t * (3.0f - (t * 2.0f));
}

/* ---- body -------------------------------------------------------------------- */

typedef struct body_props {
  br_vec com, com_vel;
  float total_mass;
  float inertia;
  float momentum; /* angular */
  br_vec offset[BR_MASS_COUNT];
} body_props;

static void body_measure(const br_bike *bike, body_props *out) {
  br_vec com = {0.0f, 0.0f}, com_vel = {0.0f, 0.0f};
  float total = 0.0f;
  for (int i = 0; i < bike->body_count; ++i) {
    const br_mass *m = &bike->m[bike->body[i]];
    com = v_add(com, v_scale(m->pos, m->mass));
    com_vel = v_add(com_vel, v_scale(m->vel, m->mass));
    total += m->mass;
  }
  com = v_div(com, total);
  com_vel = v_div(com_vel, total);

  float inertia = 0.0f, momentum = 0.0f;
  for (int i = 0; i < bike->body_count; ++i) {
    const br_mass *m = &bike->m[bike->body[i]];
    const br_vec offset = v_sub(m->pos, com);
    out->offset[i] = offset;
    inertia = (v_dot(offset, offset) * m->mass) + inertia;
    momentum = (v_cross(m->pos, m->vel) * m->mass) + momentum;
  }
  momentum -= v_cross(com, com_vel) * total;

  out->com = com;
  out->com_vel = com_vel;
  out->total_mass = total;
  out->inertia = inertia;
  out->momentum = momentum;
}

/* Role lookup from the body list. With the rider gone the wheels move up. */
static void body_roles(br_bike *bike) {
  if (bike->body_count < 3) {
    bike->state = BR_STATE_CRASHED;
  } else {
    bike->rider = bike->body[0];
  }
  bike->front = bike->body[bike->body_count < 3 ? 0 : 1];
  bike->rear = bike->body[bike->body_count < 3 ? 1 : 2];
}

static void body_remove(br_bike *bike, int8_t mass) {
  int out = 0;
  for (int i = 0; i < bike->body_count; ++i)
    if (bike->body[i] != mass) bike->body[out++] = bike->body[i];
  bike->body_count = (int8_t)out;
}

static void set_state(br_bike *bike, br_state state, const br_bike_params *p) {
  bike->state = state;
  switch (state) {
  case BR_STATE_THROTTLE:
    bike->m[bike->rear].spin = -p->wheel_torque;
    break;
  case BR_STATE_BRAKE:
    if (p->reverse) {
      bike->m[bike->rear].spin = p->wheel_torque;
    } else {
      bike->m[bike->rear].spin = 0.0f;
      bike->m[bike->front].spin = 0.0f;
    }
    break;
  case BR_STATE_CRASHED:
    body_remove(bike, bike->rider);
    break;
  default:
    break;
  }
}

/* ---- track ------------------------------------------------------------------- */

static float read_f32_be(const uint8_t *p) {
  const uint32_t bits = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
  float f;
  memcpy(&f, &bits, sizeof(f));
  return f;
}

static float seg_min_x(const br_seg *s) { return (s->b.x >= s->a.x ? s->a.x : s->b.x) - 0.76f; }
static float seg_max_x(const br_seg *s) { return (s->b.x < s->a.x ? s->a.x : s->b.x) + 0.76f; }

/* An edge value and where it first appeared, for finding the distinct edges in order. */
typedef struct edge_ref {
  float value;
  int32_t order;
} edge_ref;

static int compare_edge_ref(const void *pa, const void *pb) {
  const edge_ref *a = (const edge_ref *)pa, *b = (const edge_ref *)pb;
  if (a->value < b->value) return -1;
  if (a->value > b->value) return 1;
  return (a->order > b->order) - (a->order < b->order);
}

/* First index in sorted[0..n) whose value is >= x (n if none). */
static int32_t first_at_least(const float *sorted, int32_t n, float x) {
  int32_t lo = 0, hi = n;
  while (lo < hi) {
    const int32_t mid = lo + (hi - lo) / 2;
    if (sorted[mid] >= x) hi = mid;
    else lo = mid + 1;
  }
  return lo;
}

/* Last index in sorted[0..n) whose value is <= x (-1 if none). */
static int32_t last_at_most(const float *sorted, int32_t n, float x) {
  int32_t lo = 0, hi = n;
  while (lo < hi) {
    const int32_t mid = lo + (hi - lo) / 2;
    if (sorted[mid] <= x) lo = mid + 1;
    else hi = mid;
  }
  return lo - 1;
}

/* More bucket entries than this (about 256 MB) is not a real level: refuse it rather than stall. */
#define BR_MAX_BUCKET_ENTRIES (64 * 1024 * 1024)

/* The game's lookup table, built exactly as it builds it: every distinct segment edge (min x - 0.76,
 * max x + 0.76) in the order first seen, all but the last sorted, and for each gap between two
 * neighbouring boundaries the segments (in track order) that span it. Done here in O(n log n)
 * instead of the game's O(n^2) loops; the result is the same, entry for entry. */
static bool build_buckets(br_track *t) {
  const int32_t n = t->seg_count;
  t->bounds = (float *)calloc((size_t)n * 2 + 1, sizeof(float));
  edge_ref *edges = (edge_ref *)malloc(sizeof(edge_ref) * ((size_t)n * 2 + 1));
  if (!t->bounds || !edges) {
    free(edges);
    return false;
  }
  for (int32_t i = 0; i < n; ++i) {
    edges[2 * i] = (edge_ref){seg_min_x(&t->segs[i]), 2 * i};
    edges[2 * i + 1] = (edge_ref){seg_max_x(&t->segs[i]), 2 * i + 1};
  }
  /* Distinct values (== equal, so -0 and 0 are one), each kept as its first appearance. */
  qsort(edges, (size_t)n * 2, sizeof(edge_ref), compare_edge_ref);
  int32_t distinct = 0;
  for (int32_t i = 0; i < n * 2; ++i)
    if (distinct == 0 || !(edges[i].value == edges[distinct - 1].value)) edges[distinct++] = edges[i];
  /* The game appends each new value, then sorts all but the last one appended (the distinct value
   * whose first appearance is latest), which stays at the end. */
  int32_t last = 0;
  for (int32_t i = 1; i < distinct; ++i)
    if (edges[i].order > edges[last].order) last = i;
  t->bound_count = 0;
  for (int32_t i = 0; i < distinct; ++i)
    if (i != last || distinct == 1) t->bounds[t->bound_count++] = edges[i].value;
  if (distinct > 1) t->bounds[t->bound_count++] = edges[last].value;
  free(edges);

  t->bucket_count = t->bound_count > 1 ? t->bound_count - 1 : 0;
  t->bucket_off = (int32_t *)calloc((size_t)t->bucket_count + 2, sizeof(int32_t));
  if (!t->bucket_off) return false;
  if (t->bucket_count == 0) return true;
  /* Bucket b holds segment s when min(s) <= bounds[b] and max(s) >= bounds[b + 1]. Every bucket but
   * the last reads two sorted boundaries, so a segment's buckets there are one run, found by binary
   * search; the last bucket ends at the unsorted boundary and is checked directly. */
  const int32_t sorted = t->bound_count - 1, last_bucket = t->bucket_count - 1;
  int64_t total = 0;
  for (int pass = 0; pass < 2; ++pass) {
    if (pass == 1) {
      int32_t at = 0;
      for (int32_t b = 0; b <= t->bucket_count; ++b) {
        const int32_t count = t->bucket_off[b];
        t->bucket_off[b] = at;
        at += count;
      }
    }
    for (int32_t s = 0; s < n; ++s) {
      const float mn = seg_min_x(&t->segs[s]), mx = seg_max_x(&t->segs[s]);
      const int32_t from = first_at_least(t->bounds, sorted, mn);
      int32_t to = last_at_most(t->bounds, sorted, mx) - 1; /* bucket b needs bounds[b + 1] <= mx */
      if (to > last_bucket - 1) to = last_bucket - 1;
      for (int32_t b = from; b <= to; ++b) {
        if (pass == 0) t->bucket_off[b]++;
        else t->bucket_idx[t->bucket_off[b]++] = s;
      }
      if (to >= from && pass == 0) total += to - from + 1;
      if (mn <= t->bounds[last_bucket] && mx >= t->bounds[last_bucket + 1]) {
        if (pass == 0) {
          t->bucket_off[last_bucket]++;
          ++total;
        } else {
          t->bucket_idx[t->bucket_off[last_bucket]++] = s;
        }
      }
      if (pass == 0 && total > BR_MAX_BUCKET_ENTRIES) return false;
    }
    if (pass == 0) {
      t->bucket_idx = (int32_t *)malloc(sizeof(int32_t) * (size_t)(total > 0 ? total : 1));
      if (!t->bucket_idx) return false;
    }
  }
  /* the fill moved each start to the next bucket's start: shift back */
  for (int32_t b = t->bucket_count; b > 0; --b) t->bucket_off[b] = t->bucket_off[b - 1];
  t->bucket_off[0] = 0;
  t->bucket_off[t->bucket_count] = (int32_t)total;
  return true;
}

/* The bucket for a point at x, or -1 for none. */
static int32_t bucket_find(const br_track *t, float x) {
  int32_t lo = 0, hi = t->bound_count - 1, found = -1;
  while (lo <= hi) {
    const int32_t mid = (lo + hi) / 2;
    const float here = t->bounds[mid];
    if (here <= x && x <= t->bounds[mid + 1]) {
      found = mid;
      break;
    }
    if (x < here) hi = mid - 1;
    else lo = mid + 1;
  }
  if (found < 0 || t->bucket_count == 0) return -1;
  if (found == t->bucket_count && found > 0) found = t->bucket_count - 1;
  if (found >= t->bucket_count) return -1;
  return found;
}

/* Segment indices to test for a point at x (possibly none). */
static void bucket_query(const br_track *t, float x, const int32_t **out, int32_t *count) {
  const int32_t b = bucket_find(t, x);
  *out = b < 0 ? NULL : t->bucket_idx + t->bucket_off[b];
  *count = b < 0 ? 0 : t->bucket_off[b + 1] - t->bucket_off[b];
}

/* How substep finds the lines near a mass: the x-bucket. A tool may put a faster lookup here that gives
 * the same lines in the same order, leaving out only lines whose box cannot contain the point
 * (the bruteforce plugin's bf_sim.c does), so the physics stays the same bit for bit. */
#ifndef BR_CONTACT_QUERY
#define BR_CONTACT_QUERY(track, pos, out, count) bucket_query((track), (pos).x, (out), (count))
#endif

bool br_track_load(br_track *track, const uint8_t *data, size_t size) {
  memset(track, 0, sizeof(*track));
  if (!data || size < 40) return false;
  const float header = read_f32_be(data);
  track->values[0] = read_f32_be(data + 12);
  track->values[1] = read_f32_be(data + 16);
  track->values[2] = read_f32_be(data + 20);
  track->start = (br_vec){read_f32_be(data + 24), read_f32_be(data + 28)};
  track->finish = (br_vec){read_f32_be(data + 32), read_f32_be(data + 36)};

  /* the header size the game reads first: a broken or hostile file must not reach the cast */
  if (!isfinite(header) || header < 0.0f || header > (float)size) return false;
  const int32_t count = (int32_t)(((float)size - header) / 16.0f);
  /* no lines at all is allowed (FrameTee's blank level, or every line deleted in the editor) */
  if (count < 0 || 40 + (size_t)count * 16 > size) return false;
  track->segs = (br_seg *)malloc(sizeof(br_seg) * (size_t)(count > 0 ? count : 1));
  if (!track->segs) return false;
  track->seg_count = count;
  for (int32_t i = 0; i < count; ++i) {
    const uint8_t *p = data + 40 + (size_t)i * 16;
    track->segs[i].a = (br_vec){read_f32_be(p), read_f32_be(p + 4)};
    track->segs[i].b = (br_vec){read_f32_be(p + 8), read_f32_be(p + 12)};
  }

  /* every number must be a real one: NaN or infinity would break the sort and the physics */
  bool finite = isfinite(track->start.x) && isfinite(track->start.y) && isfinite(track->finish.x) && isfinite(track->finish.y);
  for (int32_t i = 0; i < count && finite; ++i)
    finite = isfinite(track->segs[i].a.x) && isfinite(track->segs[i].a.y) && isfinite(track->segs[i].b.x) && isfinite(track->segs[i].b.y);
  if (!finite) {
    br_track_free(track);
    return false;
  }

  /* the extent the level's out-of-level check uses: its lines', or with none, the start and finish */
  if (count == 0) {
    track->min = (br_vec){fminf(track->start.x, track->finish.x), fminf(track->start.y, track->finish.y)};
    track->max = (br_vec){fmaxf(track->start.x, track->finish.x), fmaxf(track->start.y, track->finish.y)};
  } else {
    track->min = track->max = track->segs[0].a;
  }
  for (int32_t i = 0; i < count; ++i) {
    const br_vec pts[2] = {track->segs[i].a, track->segs[i].b};
    for (int k = 0; k < 2; ++k) {
      if (pts[k].x < track->min.x) track->min.x = pts[k].x;
      if (pts[k].y < track->min.y) track->min.y = pts[k].y;
      if (pts[k].x > track->max.x) track->max.x = pts[k].x;
      if (pts[k].y > track->max.y) track->max.y = pts[k].y;
    }
  }

  if (!build_buckets(track)) {
    br_track_free(track);
    return false;
  }
  return true;
}

void br_track_free(br_track *track) {
  free(track->segs);
  free(track->bounds);
  free(track->bucket_off);
  free(track->bucket_idx);
  memset(track, 0, sizeof(*track));
}

/* ---- spawn ------------------------------------------------------------------- */

float br_tilt_from_degrees(float degrees) {
  const double radians = (double)degrees * (3.141592653589793 / 180.0);
  float tilt = (float)sin(radians);
  if (tilt > 0.5f) tilt = 0.5f;
  else if (tilt < -0.5f) tilt = -0.5f;
  return tilt;
}

static bool g_hanging_fix = false; /* the game's own default, when the remote setting is not fetched */

void br_set_hanging_fix(bool on) { g_hanging_fix = on; }
bool br_hanging_fix(void) { return g_hanging_fix; }

void br_bike_spawn(br_bike *bike, const br_track *track, int32_t bike_index) {
  const br_bike_params *p = br_bike_get(bike_index);
  memset(bike, 0, sizeof(*bike));
  bike->bike_index = bike_index;
  const br_vec s = track ? track->start : (br_vec){0.0f, 0.0f};
  const br_bike_tuning *t = tune_of(p);
  float wheel_y = p->tuned ? t->wheel_radius : 0.1f, rider_y = p->tuned ? t->wheel_radius + t->rider_height : 0.42f;
  if (br_ability_monster(p->ability)) {
    wheel_y = MONSTER_WHEEL;
    rider_y = 0.47f;
  } else if (plane_frame(p->ability)) {
    wheel_y = PLANE_REAR_WHEEL;
    rider_y = 0.42f;
  }
  bike->m[BR_RIDER].pos = v_add((br_vec){0.0f, rider_y}, s);
  bike->m[BR_FRONT].pos = v_add((br_vec){p->front_x, wheel_y}, s);
  bike->m[BR_REAR].pos = v_add((br_vec){p->rear_x, wheel_y}, s);
  /* MaxPlaneBike.alignLandingGear: the nose turned down about the rear axle until the front tire (0.026
   * smaller) is level with it. */
  if (plane_frame(p->ability)) {
    const br_vec r = bike->m[BR_REAR].pos;
    const float run = bike->m[BR_FRONT].pos.x - r.x;
    if (run > 0.05f && isfinite(run)) {
      const float sn = -0.026f / run, cs = sqrtf(1.0f - (sn * sn));
      br_vec *turn[2] = {&bike->m[BR_FRONT].pos, &bike->m[BR_RIDER].pos};
      for (int i = 0; i < 2; ++i) {
        const float dx = turn[i]->x - r.x, dy = turn[i]->y - r.y;
        turn[i]->x = (r.x + (cs * dx)) - (sn * dy);
        turn[i]->y = r.y + (sn * dx) + (cs * dy);
      }
    }
  }
  bike->m[BR_RIDER].mass = t->rider_mass;
  bike->m[BR_FRONT].mass = t->front_mass;
  bike->m[BR_REAR].mass = t->rear_mass;
  bike->body[0] = BR_RIDER;
  bike->body[1] = BR_FRONT;
  bike->body[2] = BR_REAR;
  bike->body_count = 3;
  bike->rider = BR_RIDER;
  bike->front = BR_FRONT;
  bike->rear = BR_REAR;
  bike->state = BR_STATE_COAST;
}

/* ---- wheel / ground contact ---------------------------------------------------- */

/* Pushes mass `w` out of segment `s` and applies drive or brake along it.
 * Returns the ground-spring force magnitude, 0 when not touching. */
/* MaxMonsterBike.climbingTraction: up to 64% more drive up a steep slope while slow and pressed down. */
static float monster_climb(float accel, float ax, float ay, float speed, float strength) {
  const float len = sqrtf((ax * ax) + (ay * ay));
  if (len <= 0.0f || strength <= 0.0f) return accel;
  const float sign = copysignf(1.0f, accel);
  const float up = (ay * sign) / len;
  if (up <= 0.2f) return accel;
  return accel * ((jmin(1.0f, (up - 0.2f) / 0.57f) * 0.64f *
                   jmax(0.0f, jmin(1.0f, (3.75f - jmax(0.0f, (sign * speed) / len)) / 2.5f)) * jmin(1.0f, strength / 2.8f)) +
                  1.0f);
}

static float contact(br_mass *w, const br_seg *s, float dt, const br_bike_params *p, bool drive, bool brake, bool reverse,
                     float radius) {
  const br_bike_tuning *t = tune_of(p);
  /* the game squares the ground spring's rest at run time: 0.1f * 0.1f is the 0.010000001f it always had */
  const float reach = p->tuned || br_ability_monster(p->ability) || br_ability_plane(p->ability) ? radius * radius : 0.010000001f;
  const br_vec touch = closest_point(w->pos, s->a, s->b);
  if (v_len_sq(v_sub(w->pos, touch)) >= reach) return 0.0f;

  const br_vec normal = {s->a.y - s->b.y, s->b.x - s->a.x};
  const spring ground = {t->ground_stiffness, t->ground_damping, radius};
  const br_vec ground_force = spring_force(&ground, w->pos, w->vel, touch, (br_vec){0.0f, 0.0f});
  const float strength = v_len(ground_force);
  const br_vec push = v_scale(v_project(ground_force, normal), -1.0f);
  w->vel = v_add(w->vel, v_scale(v_div(push, w->mass), dt));

  const br_vec along = v_sub(s->b, s->a);
  const float along_len = v_len(along);
  if (drive || reverse) {
    const float speed = v_dot(along, w->vel);
    float accel = fabsf((speed * p->power) / along_len) < p->top_speed ? p->power / along_len
                                                                         : p->top_speed / fabsf(v_dot(along, w->vel));
    if (orient(s->a, s->b, w->pos) < 0.0f) accel *= -1.0f;
    if (reverse) accel *= -1.0f;
    if (drive && !reverse && br_ability_monster(p->ability)) accel = monster_climb(accel, along.x, along.y, speed, strength);
    w->vel = v_add(w->vel, v_scale(along, accel * dt));
  } else if (brake) {
    const float against = v_dot(along, w->vel) <= 0.0f ? 1.0f : -1.0f;
    w->vel = v_add(w->vel, v_scale(along, ((p->brake / along_len) * dt) * against));
  }

  /* Visual wheel spin from the contact. */
  const br_vec r = v_sub(w->pos, touch);
  const float rate = ((w->vel.y * r.x) - (w->vel.x * r.y)) / ((r.y * r.y) + (r.x * r.x));
  w->spin = (float)((double)rate * 57.29577951308232);
  return strength;
}

/* fmodf(x, 360.0f), bit for bit: fmod is exact, so for |x| < 360 it is x, and for 360 <= |x| < 720 it is
 * x -/+ 360 (exact by Sterbenz); only other values (and -360, whose fmod is -0) take the slow library call. */
static float wrap_360(float x) {
  if (x > -360.0f && x < 360.0f) return x;
  if (x >= 360.0f && x < 720.0f) return x - 360.0f;
  if (x < -360.0f && x > -720.0f) return x + 360.0f;
  return fmodf(x, 360.0f);
}

/* ---- the offline mod's ability physics -------------------------------------------
 * Ported from Bike Race Offline's MaxMagnet, MaxMonsterBike and MaxPlaneBike in the same float operations
 * and order, at the places its ub.a.h substep calls them. */

/* MaxMagnet.acceleration: 36 within 0.1 of a line, easing to 0 at 0.72. */
static float magnet_accel(float d) {
  if (!isfinite(d) || d >= 0.72f || d < 0.0f) return 0.0f;
  const float m = 1.0f - (jmax(0.0f, d - 0.1f) / 0.62f);
  return 36.0f * m * m;
}

/* MaxMagnet.apply, after gravity: each wheel (front, then rear) is pulled towards the nearest point of the
 * nearest line its x-bucket holds, when that is closer than 0.72. */
static void magnet_pull(br_bike *bike, const br_track *track, float dt) {
  for (int i = 1; i <= 2; ++i) {
    br_mass *w = &bike->m[bike->body[i]];
    const float px = w->pos.x, py = w->pos.y;
    const int32_t *idx;
    int32_t n;
    bucket_query(track, px, &idx, &n);
    float best = 0.5184f, cx = 0.0f, cy = 0.0f;
    for (int32_t k = 0; k < n; ++k) {
      const br_seg *s = &track->segs[idx[k]];
      const float ax = s->a.x, ay = s->a.y, dx = s->b.x - ax, dy = s->b.y - ay;
      const float len2 = (dx * dx) + (dy * dy);
      if (!isfinite(len2) || len2 <= 1.0E-10f) continue;
      const float u = jmax(0.0f, jmin(1.0f, (((px - ax) * dx) + ((py - ay) * dy)) / len2));
      const float ox = (ax + (dx * u)) - px, oy = (ay + (u * dy)) - py;
      const float d2 = (ox * ox) + (oy * oy);
      if (d2 < best) {
        best = d2;
        cx = ox;
        cy = oy;
      }
    }
    if (best < 0.5184f && best >= 1.0E-10f) {
      const float d = sqrtf(best);
      const float a = (magnet_accel(d) * dt) / d;
      w->vel.x = w->vel.x + (cx * a);
      w->vel.y = w->vel.y + (cy * a);
    }
  }
}

/* MaxMonsterBike.Suspension.step, before the frame springs: the rider springs' extra length. Holding the
 * ability extends the suspension 0.22 (fast) and, with a wheel down, kicks 0.97 more that fades in 0.085 s. */
static float monster_suspension(br_bike *bike, bool held, bool touched, float dt) {
  const bool kick = bike->monster_seen && touched;
  bike->monster_seen = true;
  if (dt <= 0.0f || dt > 0.1f) {
    bike->monster_ride = held ? 0.22f : 0.0f;
    bike->monster_boost = 0.0f;
    bike->monster_held = held;
    return bike->monster_ride;
  }
  if (!held) bike->monster_boost = 0.0f;
  else if (!bike->monster_held) bike->monster_boost = 0.085f;
  bike->monster_held = held;
  const float target = held ? 0.22f : 0.0f;
  const float ride = bike->monster_ride;
  bike->monster_ride = ride + ((target - ride) * jmin(1.0f, (held ? 40.0f : 18.0f) * dt));
  const float boost = kick ? (bike->monster_boost * 0.97f) / 0.085f : 0.0f;
  bike->monster_boost = jmax(0.0f, bike->monster_boost - dt);
  return bike->monster_ride + boost;
}

static float monster_stop_squared(float x) {
  const float h = (float)hypot((double)x, 0.41999998688697815) - 0.1f;
  return h * h;
}

static float monster_stop_height(float stop_sq, float along) { return sqrtf(jmax(0.0f, stop_sq - (along * along))); }

/* MaxMonsterBike.limitCompression, after the move: the rider may not sink closer than 0.1 above either
 * wheel's top. It is pushed back out along the wheelbase normal (and along the strongest line under the wheel
 * that limits it), and the closing speed is taken out. `rear_seg` / `front_seg`: the lines pressing hardest
 * on each wheel this substep, or NULL. */
static void monster_limit(br_bike *bike, const br_seg *rear_seg, const br_seg *front_seg) {
  static float front_stop_sq = -1.0f, rear_stop_sq;
  if (front_stop_sq < 0.0f) {
    front_stop_sq = monster_stop_squared(0.39f);
    rear_stop_sq = monster_stop_squared(-0.145f);
  }
  br_mass *body = &bike->m[BR_RIDER], *front = &bike->m[BR_FRONT], *rear = &bike->m[BR_REAR];
  const float bx = body->pos.x, by = body->pos.y;
  const float fdx = bx - front->pos.x, fdy = by - front->pos.y;
  const float rdx = bx - rear->pos.x, rdy = by - rear->pos.y;
  if (!((fdx * fdx) + (fdy * fdy) < front_stop_sq || (rdx * rdx) + (rdy * rdy) < rear_stop_sq)) return;
  const float axx = rdx - fdx, axy = rdy - fdy;
  const float len = sqrtf((axx * axx) + (axy * axy));
  if (len <= 0.001f) return;
  const float alx = axx / len, aly = axy / len;
  const float upx = -aly, upy = alx;
  const float fstop = monster_stop_height(front_stop_sq, (fdx * alx) + (fdy * aly));
  const float rstop = monster_stop_height(rear_stop_sq, (rdx * alx) + (aly * rdy));
  const float stop = jmax(fstop, rstop);
  const float depth = stop - ((rdx * upx) + (rdy * upy));
  if (depth <= 0.0f) return;
  const float liftx = depth * upx, lifty = depth * upy;
  const br_seg *seg = fstop >= rstop ? front_seg : rear_seg;
  if (!seg) seg = rear_seg ? rear_seg : front_seg;
  float dirx = (-upx) / 3.0f, diry = (-upy) / 3.0f;
  if (seg) {
    const float sx = seg->b.x - seg->a.x, sy = seg->b.y - seg->a.y;
    const float sq = (sx * sx) + (sy * sy);
    if (sq > 1.0E-8f) {
      const float k = ((upx * sx) + (upy * sy)) / (sq * (-3.0f));
      dirx = sx * k;
      diry = k * sy;
    }
  }
  const float shx = depth * dirx, shy = depth * diry;
  body->pos.x = body->pos.x + (liftx + shx);
  body->pos.y = body->pos.y + (lifty + shy);
  front->pos.x = front->pos.x + shx;
  front->pos.y = front->pos.y + shy;
  rear->pos.x = rear->pos.x + shx;
  rear->pos.y = rear->pos.y + shy;
  if (stop <= 0.01f) return;
  const float vx = body->vel.x, vy = body->vel.y;
  float closing = fstop == stop ? ((front->vel.x - vx) * (fdx + liftx)) + ((front->vel.y - vy) * (fdy + lifty)) : 0.0f;
  if (rstop == stop) closing = jmax(closing, ((rear->vel.x - vx) * (rdx + liftx)) + ((rear->vel.y - vy) * (rdy + lifty)));
  if (closing > 0.0f) {
    const float rate = closing / stop;
    const float dvx = rate * dirx, dvy = rate * diry;
    body->vel.x = vx + (rate * upx) + dvx;
    body->vel.y = vy + (rate * upy) + dvy;
    front->vel.x = front->vel.x + dvx;
    front->vel.y = front->vel.y + dvy;
    rear->vel.x = rear->vel.x + dvx;
    rear->vel.y = rear->vel.y + dvy;
  }
}

/* MaxMonsterBike.airSteeringMomentum: in the air the monster turns a third harder, more for a heavier spread. */
static float monster_air_steer(float target, float inertia) {
  if (inertia <= 0.0f || !isfinite(inertia)) return target;
  return target * 1.3333334f * jmin(2.5f, inertia / 0.21158333f);
}

/* MaxPlaneBike's runway lift, from the line under the rear wheel. */
static float plane_runway_lift(const br_seg *s, float vx, float vy, float hx, float hy, float tilt) {
  if (!s) return 0.0f;
  const float sx = s->b.x - s->a.x, sy = s->b.y - s->a.y;
  const float len = sqrtf((sx * sx) + (sy * sy));
  if (len <= 1.0E-6f || !isfinite(len)) return 0.0f;
  const float ux = sx / len, uy = sy / len;
  const float along = (vx * ux) + (vy * uy);
  const float sign = copysignf(1.0f, along);
  const float speed = jsmooth(1.9f, 4.65f, fabsf(along));
  const float aligned = jsmooth(0.16f, 0.72f, ((hx * ux) + (hy * uy)) * sign);
  const float pitch = (hy * ux) - (hx * uy);
  return sign * 2.32f * jmax(jsmooth(0.045f, 0.31f, tilt * sign), jsmooth(0.07f, 0.34f, pitch) * 0.62f) * speed * aligned *
         ((jsmooth(-0.08f, 0.27f, pitch) * 0.33f) + 0.67f) * jsmooth(-0.85f, -0.1f, (vy * ux) - (vx * uy));
}

/* MaxPlaneBike.Rig.applyForce: turns the centre's velocity by the lift and slows it by the drag, as the same
 * change on all three masses. */
static void plane_force(br_bike *bike, float vx, float vy, float speed, float lift, float drag, float dt) {
  if (lift == 0.0f && drag == 0.0f) return;
  const float turn = (lift * dt) / speed;
  const float keep = jmax(0.0f, 1.0f - ((drag * dt) / speed)) / sqrtf((turn * turn) + 1.0f);
  const float dx = ((vx - (vy * turn)) * keep) - vx;
  const float dy = (((vx * turn) + vy) * keep) - vy;
  for (int i = 0; i < BR_MASS_COUNT; ++i) {
    bike->m[i].vel.x = bike->m[i].vel.x + dx;
    bike->m[i].vel.y = bike->m[i].vel.y + dy;
  }
}

/* MaxPlaneBike.Rig.step, before the lean: lift and drag from the centre's velocity (`com_vel`, measured with
 * the lean's momentum). Rolling on the rear wheel the wings load up as runway lift; in the air the lift
 * follows the wheelbase's angle of attack and the tilt; braking folds the wings (drag only). */
/* The wings' forces for one step; returns how strongly they trail air (the wake's strength). */
static float plane_wings(br_bike *bike, const br_bike_params *p, float tilt, float dt, bool brake, br_vec com_vel,
                         const br_seg *rear_seg) {
  const bool rear_down = bike->rear_touch;
  const bool nose_down = !rear_down && bike->front_touch;
  const float airborne = rear_down || nose_down ? 0.0f : jmin(0.4f, bike->plane_airborne + dt);
  bike->plane_airborne = airborne;
  float recovery = bike->plane_recovery;
  if (nose_down || recovery > 0.0f) {
    recovery = nose_down ? 0.18f : jmax(0.0f, recovery - dt);
    bike->plane_recovery = recovery;
  }
  const float g = -p->gravity.y;
  if (nose_down || (brake && rear_down) || g <= 0.0f || !isfinite(g)) {
    bike->plane_runway = 0.0f;
    return 0.0f;
  }
  const float vx = com_vel.x, vy = com_vel.y;
  const float v2 = (vx * vx) + (vy * vy);
  if (v2 <= 1.0E-4f || !isfinite(v2)) {
    bike->plane_runway = 0.0f;
    return 0.0f;
  }
  const float wx = bike->m[BR_FRONT].pos.x - bike->m[BR_REAR].pos.x, wy = bike->m[BR_FRONT].pos.y - bike->m[BR_REAR].pos.y;
  const float w2 = (wx * wx) + (wy * wy);
  if (w2 <= 1.0E-6f || !isfinite(w2)) return 0.0f;
  const float inv = 1.0f / sqrtf(w2);
  const float hx = wx * inv, hy = inv * wy;
  const float speed = sqrtf(v2);
  const float settle = 1.0f - jsmooth(0.0f, 0.18f, recovery);
  const float runway = bike->plane_runway;
  if (rear_down) {
    const float lift = runway + (((plane_runway_lift(rear_seg, vx, vy, hx, hy, tilt) * g) - runway) * jmin(1.0f, 16.0f * dt));
    bike->plane_runway = lift;
    plane_force(bike, vx, vy, speed, lift * settle, (fabsf(lift) * 0.3f) * settle, dt);
    return 0.0f;
  }
  const float parasitic = v2 * 0.016f;
  if (brake) {
    bike->plane_runway = 0.0f;
    plane_force(bike, vx, vy, speed, 0.0f, parasitic, dt);
    return 0.0f;
  }
  const float forward = (vx * hx) + (vy * hy);
  const float s2 = jsmooth(1.2f, 3.9f, forward);
  const float s3 = jsmooth(2.65f, 5.5f, forward);
  const float attack = ((vx * hy) - (hx * vy)) / speed;
  const float stick = jclamp(tilt / 0.38f, -1.0f, 1.0f);
  const float s4 = jsmooth(0.1f, 0.31f, airborne) * jsmooth(2.65f, 5.4f, speed);
  const float bank = fabsf(stick) * s4;
  const float stall = jsmooth((0.07f * bank) + 0.39f, (0.12f * bank) + 0.76f, fabsf(attack));
  const float c = jclamp((jclamp(vx / (0.68f * speed), -1.0f, 1.0f) * 0.47f * (1.0f - (0.94f * bank))) + (attack * 2.45f) +
                             (stick * 0.25f * s4),
                         -1.0f, 1.0f) *
                  (1.0f - stall);
  float lift = ((((1.47f * s3) + 1.13f) * g) + (speed * 4.2f * bank)) * s2 * c;
  float drag = parasitic + (g * s2 * ((0.048f * c * c) + 0.022f + (0.14f * stall)) * settle);
  if (runway != 0.0f) {
    const float s6 = jsmooth(0.0f, 0.16f, airborne);
    if (s6 >= 1.0f) bike->plane_runway = 0.0f;
    lift = ((lift - runway) * s6) + runway;
    const float rd = (fabsf(runway) * 0.3f) * settle;
    drag = rd + (s6 * (drag - rd));
  }
  plane_force(bike, vx, vy, speed, lift * settle, drag, dt);
  return jsmooth(1.2f, 2.65f, forward) * ((s3 * 0.62f) + 0.38f) * (1.0f - (stall * 0.7f)) * settle;
}

/* MaxPlaneBike.Rig.step: the wings, then the wake's strength eased toward theirs (fadeTrail). */
static void plane_airflow(br_bike *bike, const br_bike_params *p, float tilt, float dt, bool brake, br_vec com_vel,
                          const br_seg *rear_seg) {
  if (dt <= 0.0f || dt > 0.1f || !isfinite(tilt)) return;
  const float wake = plane_wings(bike, p, tilt, dt, brake, com_vel, rear_seg);
  const float trail = bike->plane_trail;
  bike->plane_trail = trail + ((wake - trail) * jmin(1.0f, 8.0f * dt));
  bike->plane_trail_time += dt;
}

/* MaxPlaneBike.helmetPosition: the plane's crash point, in the cockpit above the wheelbase's middle. */
static br_vec plane_helmet(const br_bike *bike) {
  const br_vec r = bike->m[BR_REAR].pos, f = bike->m[BR_FRONT].pos;
  const float dx = f.x - r.x, dy = f.y - r.y;
  const float len = (float)hypot((double)dx, (double)dy);
  if (len <= 0.05f || !isfinite(len)) return bike->m[BR_RIDER].pos;
  const float ux = dx / len, uy = dy / len;
  return (br_vec){((r.x + (dx * 0.5f)) + (ux * 0.03573334f)) - (uy * 0.25716668f), r.y + (dy * 0.5f) + (uy * 0.03573334f) + (ux * 0.25716668f)};
}

/* ---- stepping ---------------------------------------------------------------- */

static void substep(br_bike *bike, const br_track *track, const br_input *in, float dt, const br_bike_params *p) {
  /* 1. gravity */
  for (int i = 0; i < bike->body_count; ++i) {
    br_mass *m = &bike->m[bike->body[i]];
    m->vel = v_add(m->vel, v_scale(p->gravity, dt));
  }
  if (br_ability_magnet(p->ability) && magnet_input(p, in) && bike->state != BR_STATE_CRASHED && bike->body_count >= 3)
    magnet_pull(bike, track, dt);

  /* 2. frame springs */
  body_roles(bike);
  if (bike->state != BR_STATE_CRASHED) {
    const br_bike_tuning *t = tune_of(p);
    const float axle = rider_axle_height(p, t);
    spring rider_rear = {t->frame_stiffness, t->frame_damping, rest_to_rider(p->rear_x, axle)};
    spring rider_front = {t->frame_stiffness, t->frame_damping, rest_to_rider(p->front_x, axle)};
    spring wheelbase = {t->frame_stiffness, t->frame_damping, p->front_x - p->rear_x};
    if (br_ability_monster(p->ability)) {
      /* soft rider springs 0.085 short, lengthened by the suspension; the wheelbase grows up to 0.16 with it */
      const float ext = monster_suspension(bike, monster_input(p, in), bike->rear_touch || bike->front_touch, dt);
      rider_rear = (spring){235.0f, 9.0f, (rider_rear.rest - 0.085f) + ext};
      rider_front = (spring){235.0f, 9.0f, (rider_front.rest - 0.085f) + ext};
      wheelbase.rest = wheelbase.rest + ((bike->monster_ride / 0.22f) * 0.16f);
    }
    spring_apply(&rider_rear, &bike->m[bike->rider], &bike->m[bike->rear], dt);
    spring_apply(&rider_front, &bike->m[bike->rider], &bike->m[bike->front], dt);
    spring_apply(&wheelbase, &bike->m[bike->rear], &bike->m[bike->front], dt);
  }
  body_roles(bike);

  /* 3. drive state */
  if (bike->body_count < 3) set_state(bike, BR_STATE_CRASHED, p);
  else if (in->brake) set_state(bike, BR_STATE_BRAKE, p);
  else if (in->throttle) set_state(bike, BR_STATE_THROTTLE, p);
  else set_state(bike, BR_STATE_COAST, p);

  /* 4. contacts */
  bike->rear_touch = false;
  bike->front_touch = false;
  const int8_t rear = bike->body[bike->body_count - 1];
  const int8_t front = bike->body[bike->body_count - 2];
  const bool braking = bike->state == BR_STATE_BRAKE;

  const br_bike_tuning *t = tune_of(p);
  /* The phase ability: while the ability input is on, the bike is a full ghost: nothing touches a line. */
  const bool wheels_solid = !(br_ability_phases(p->ability) && in->ability);
  const int32_t *idx;
  int32_t n;
  /* The wheel radius goes with the mass (the plane's front tire is smaller), as the game's contact picks it. */
  const float rear_radius = br_bike_wheel_radius(p, rear == BR_FRONT), front_radius = br_bike_wheel_radius(p, front == BR_FRONT);
  /* the line pressing hardest on each wheel (the game's ub.a m and n), for the plane and the monster */
  const br_seg *rear_seg = NULL, *front_seg = NULL;
  float rear_best = 0.0f, front_best = 0.0f;
  BR_CONTACT_QUERY(track, bike->m[rear].pos, &idx, &n);
  if (!wheels_solid) n = 0;
  for (int32_t i = 0; i < n; ++i) {
    const br_seg *s = &track->segs[idx[i]];
    if (!seg_box_contains(s, t->wheel_margin, bike->m[rear].pos)) continue;
    const float f = contact(&bike->m[rear], s, dt, p, bike->state == BR_STATE_THROTTLE, braking && !p->reverse, braking && p->reverse,
                            rear_radius);
    if (f > 0.0f) {
      bike->rear_touch = true;
      if (!rear_seg || f > rear_best) {
        rear_seg = s;
        rear_best = f;
      }
    }
  }

  BR_CONTACT_QUERY(track, bike->m[front].pos, &idx, &n);
  if (!wheels_solid) n = 0;
  for (int32_t i = 0; i < n; ++i) {
    const br_seg *s = &track->segs[idx[i]];
    if (!seg_box_contains(s, t->wheel_margin, bike->m[front].pos)) continue;
    const bool drive = bike->state == BR_STATE_THROTTLE && !bike->rear_touch && p->all_wheel;
    const bool rev = braking && p->reverse && !bike->rear_touch && p->all_wheel;
    const float f = contact(&bike->m[front], s, dt, p, drive, braking && !p->reverse, rev, front_radius);
    if (f > 0.0f) {
      bike->front_touch = true;
      if (!front_seg || f > front_best) {
        front_seg = s;
        front_best = f;
      }
    }
  }

  if (bike->body_count == 3 && p->body_collides && wheels_solid) {
    const int8_t rider = bike->body[0];
    const float rider_radius = br_bike_wheel_radius(p, false);
    BR_CONTACT_QUERY(track, bike->m[rider].pos, &idx, &n);
    for (int32_t i = 0; i < n; ++i) {
      const br_seg *s = &track->segs[idx[i]];
      if (seg_box_contains(s, t->head_margin, bike->m[rider].pos)) contact(&bike->m[rider], s, dt, p, false, true, false, rider_radius);
    }
  }

  /* 5. integrate */
  body_roles(bike);
  for (int i = 0; i < bike->body_count; ++i) {
    br_mass *m = &bike->m[bike->body[i]];
    m->pos = v_add(m->pos, v_scale(m->vel, dt));
    m->angle = wrap_360((m->spin * dt) + m->angle);
  }
  if (br_ability_monster(p->ability) && bike->state != BR_STATE_CRASHED) monster_limit(bike, rear_seg, front_seg);

  /* 6. lean towards the tilt target */
  body_props props; /* measured below, where the lean needs it (nothing between reads it) */
  body_roles(bike);

  /* The ghost hanging fix (8.33.0): a line through the rider-front and rider-rear frame lines for
   * 0.4 s swaps the wheels and mirrors the rider through their midpoint. Lines come from the plain
   * x-bucket lookup at the first body mass, as the game's. A phasing bike touches no line. */
  if (g_hanging_fix && p->unbreakable && !p->body_collides) {
    bool hanging = false;
    if (bike->state != BR_STATE_CRASHED && bike->body_count == 3 && wheels_solid) {
      bucket_query(track, bike->m[bike->body[0]].pos.x, &idx, &n);
      const br_vec rider = bike->m[bike->rider].pos;
      for (int32_t i = 0; i < n && !hanging; ++i) {
        const br_seg *s = &track->segs[idx[i]];
        hanging = segments_cross(s->a, s->b, rider, bike->m[bike->front].pos) &&
                  segments_cross(s->a, s->b, rider, bike->m[bike->rear].pos);
      }
    }
    bike->hang_time = hanging ? bike->hang_time + dt : 0.0f;
    if (bike->hang_time >= 0.4f) {
      br_vec *fr = &bike->m[bike->front].pos, *re = &bike->m[bike->rear].pos, *ri = &bike->m[bike->rider].pos;
      const float mx = (fr->x + re->x) * 0.5f, my = (fr->y + re->y) * 0.5f;
      const br_vec old_front = *fr;
      *fr = *re;
      *re = old_front;
      ri->x = (mx * 2.0f) - ri->x;
      ri->y = (my * 2.0f) - ri->y;
      bike->hang_time = 0.0f;
    }
  }
  if (bike->state != BR_STATE_CRASHED) {
    float target = p->lean_gain * in->tilt;
    body_measure(bike, &props);
    if (br_ability_monster(p->ability) && !bike->rear_touch && !bike->front_touch) target = monster_air_steer(target, props.inertia);
    /* the plane's wings act after the measure, so the lean below uses the momentum from before them */
    if (br_ability_plane(p->ability)) plane_airflow(bike, p, in->tilt, dt, in->brake, props.com_vel, rear_seg);
    const float torque = (((target - props.momentum) * 15.0f) * dt) / props.inertia;
    if (!bike->front_touch || torque >= 0.0f) {
      for (int i = 0; i < bike->body_count; ++i) {
        br_mass *m = &bike->m[bike->body[i]];
        m->vel = v_add(m->vel, v_scale(rotate_quarter(props.offset[i]), torque));
      }
    }
  }
  body_roles(bike);
}

static void crash_check(br_bike *bike, const br_track *track, const br_bike_params *p) {
  if (bike->ability_on && br_ability_phases(p->ability)) return; /* a phasing bike is a full ghost: it cannot crash */
  const br_bike_tuning *t = tune_of(p);
  const float crash_sq = p->tuned ? t->crash_radius * t->crash_radius : 0.0025000002f;
  /* The plane crashes at its helmet, not the rider mass (which still picks the lines to test); the monster
   * only by the distance, so lines may cross its tall frame. */
  const br_vec head = plane_frame(p->ability) ? plane_helmet(bike) : bike->m[bike->rider].pos;
  for (int32_t i = 0; i < track->seg_count; ++i) {
    if (bike->state == BR_STATE_CRASHED || p->unbreakable) return;
    const br_seg *s = &track->segs[i];
    const br_vec rider = head;
    if (!seg_box_contains(s, t->head_margin, bike->m[bike->rider].pos)) continue;
    bool hit = !br_ability_monster(p->ability) && (segments_cross(s->a, s->b, rider, bike->m[bike->front].pos) ||
                                                    segments_cross(rider, bike->m[bike->rear].pos, s->a, s->b));
    if (!hit) hit = v_len_sq(v_sub(closest_point(rider, s->a, s->b), rider)) <= crash_sq;
    if (hit) {
      set_state(bike, BR_STATE_CRASHED, p);
      bike->crashed = true;
    }
  }
}

/* The end of a frame, after the crash check, as the game does it: the finish counts even on the frame
 * the bike crashes (the game checks it after the crash check; a rider that crashed earlier is out of
 * the bike and no longer moves with it), and a rider who has left the level (more than 1 to the left
 * or right of the track's extent, or 0.5 below its lowest point) ends the run as a failure. */
static void frame_end(br_bike *bike, const br_track *track, const br_bike_params *p, bool was_crashed) {
  if (was_crashed || bike->finished) return;
  const br_vec rider = bike->m[bike->rider].pos;
  if (rider.x > track->finish.x && rider.y > track->finish.y) {
    bike->finished = true;
    return;
  }
  if (!bike->crashed && (rider.x < track->min.x - 1.0f || rider.x > track->max.x + 1.0f || rider.y < track->min.y - 0.5f)) {
    set_state(bike, BR_STATE_CRASHED, p);
    bike->crashed = true;
  }
}

void br_frame(br_bike *bike, const br_track *track, const br_input *input) {
  if (!bike || !track) return;
  const br_bike_params *p = br_bike_get(bike->bike_index);

  /* The game splits each rendered frame into substeps of at most ~3 ms. A fixed
   * 60 fps frame gives 6 substeps of 1/360 s at upgrade level 0. */
  const double frame = 1.0 / 60.0;
  const double slices = frame / 0.003000000026077032 + 1.0;
  const int substeps = (int)((double)p->level_mult * slices);
  const float dt = (float)(frame / (double)(int)slices);

  br_input in = *input;
  if (in.tilt > 0.5f) in.tilt = 0.5f;
  else if (in.tilt < -0.5f) in.tilt = -0.5f;

  const bool was_crashed = bike->crashed;
  in.ability = in.ability && br_ability_uses_input(p->ability);
  in.ability2 = in.ability2 && br_ability_uses_input2(p->ability);
  bike->ability_on = in.ability;
  bike->ability2_on = in.ability2;
  for (int i = 0; i < substeps; ++i) substep(bike, track, &in, dt, p);

  crash_check(bike, track, p);
  frame_end(bike, track, p, was_crashed);
}
