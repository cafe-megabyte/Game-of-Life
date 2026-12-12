// Editing (plan 9.3) and random soups (plan 9.4).
//
// Rectangles are inclusive cell coordinates. Every function works on the
// universe and runs on the coordinator under coord_enter (the adapter takes
// the lock). Structural operations (clip, clear, combine) work on the trees
// directly; operations that move cells (paste at an offset, rotate, mirror,
// random fill) read rows with for_each_row and write through the loader's
// builder, then combine the result with the universe.
#include "engine.h"

typedef struct Rect { int64_t x0, y0, x1, y1; } Rect;

enum { COMBINE_OR = 0, COMBINE_XOR = 1, COMBINE_ANDNOT = 2 };
enum { PASTE_OR = 0, PASTE_COPY = 1, PASTE_XOR = 2 };
enum { TRANSFORM_CW = 0, TRANSFORM_CCW = 1, TRANSFORM_FLIP_X = 2, TRANSFORM_FLIP_Y = 3, TRANSFORM_180 = 4 };
enum { SYMMETRY_C1 = 0, SYMMETRY_C2 = 1, SYMMETRY_C4 = 2, SYMMETRY_D2 = 3, SYMMETRY_D4 = 4, SYMMETRY_D8 = 5 };

static uint32_t combine(Worker *w, uint32_t a, uint32_t b, uint32_t level, int op) {
    if (op == COMBINE_OR) return hl_or(w, a, b, level);
    if (!hl_population(b, level)) return a;
    if (!hl_population(a, level)) return op == COMBINE_XOR ? b : a;
    if (a == b) return hl_empty(level);
    if (level == LEAF_LEVEL) {
        uint16_t rows[16];
        for (int r = 0; r < 16; ++r) {
            uint16_t x = leaf_at(a)->row[r], y = leaf_at(b)->row[r];
            rows[r] = op == COMBINE_XOR ? (uint16_t)(x ^ y) : (uint16_t)(x & ~y);
        }
        return hl_leaf(w, rows);
    }
    const Node *na = node_at(a), *nb = node_at(b);
    uint32_t c[4];
    for (int q = 0; q < 4; ++q) c[q] = combine(w, na->child[q], nb->child[q], level - 1, op);
    return hl_node(w, c[0], c[1], c[2], c[3], level);
}

// Keeps the cells inside (keep_inside) or outside the rectangle. (nx, ny) is
// the node's north-west corner.
static uint32_t mask(Worker *w, uint32_t node, uint32_t level, int64_t nx, int64_t ny, const Rect *r, int keep_inside) {
    if (!hl_population(node, level)) return node;
    int64_t ex = nx + ((int64_t)1 << level) - 1, ey = ny + ((int64_t)1 << level) - 1;
    if (nx >= r->x0 && ex <= r->x1 && ny >= r->y0 && ey <= r->y1) return keep_inside ? node : hl_empty(level);
    if (ex < r->x0 || nx > r->x1 || ey < r->y0 || ny > r->y1) return keep_inside ? hl_empty(level) : node;
    if (level == LEAF_LEVEL) {
        uint16_t cols = 0, rows[16];
        for (int b = 0; b < 16; ++b) if (nx + b >= r->x0 && nx + b <= r->x1) cols |= (uint16_t)(1u << b);
        for (int y = 0; y < 16; ++y) {
            uint16_t m = (ny + y >= r->y0 && ny + y <= r->y1) ? cols : 0;
            if (!keep_inside) m = (uint16_t)~m;
            rows[y] = leaf_at(node)->row[y] & m;
        }
        return hl_leaf(w, rows);
    }
    int64_t half = (int64_t)1 << (level - 1);
    const Node *n = node_at(node);
    uint32_t c[4];
    for (int q = 0; q < 4; ++q)
        c[q] = mask(w, n->child[q], level - 1, nx + (q & 1 ? half : 0), ny + (q & 2 ? half : 0), r, keep_inside);
    return hl_node(w, c[0], c[1], c[2], c[3], level);
}

static int64_t north_west(uint32_t level) { return -((int64_t)1 << (level - 1)); }

// Brings two trees to the same level (both stay centred on the origin).
static void match_levels(Worker *w, uint32_t *a, uint32_t *la, uint32_t *b, uint32_t *lb) {
    while (*la < *lb) { *a = hl_expand(w, *a, *la); ++*la; }
    while (*lb < *la) { *b = hl_expand(w, *b, *lb); ++*lb; }
}

// Replaces the universe with universe (op) other; restores it on failure.
static int apply(uint32_t other, uint32_t other_level, int op) {
    Engine *e = engine();
    Worker *w = coordinator();
    Universe *u = &e->universe, saved = *u;
    uint32_t root = u->root, level = u->level;
    match_levels(w, &root, &level, &other, &other_level);
    root = combine(w, root, other, level, op);
    if (hl_memory_failed()) { *u = saved; ATOMIC_STORE(&e->abort_jobs, 0u); return GOL_ERROR_MEMORY; }
    u->root = root; u->level = level;
    hl_shrink(w, u);
    return GOL_OK;
}

static bool valid_rect(const Rect *r) { return r->x0 <= r->x1 && r->y0 <= r->y1; }

// ---- Clip and clear -----------------------------------------------------------------------

// The cells of the universe inside the rectangle, as a new held root.
uint32_t edit_clip(Rect r) {
    Universe *u = &engine()->universe;
    if (!valid_rect(&r)) return 0;
    uint32_t node = mask(coordinator(), u->root, u->level, north_west(u->level), north_west(u->level), &r, 1);
    if (hl_memory_failed()) { ATOMIC_STORE(&engine()->abort_jobs, 0u); return 0; }
    return root_acquire_level(node, u->level);
}

int edit_clear(Rect r, int inside) {
    Engine *e = engine();
    Universe *u = &e->universe;
    if (!valid_rect(&r)) return GOL_ERROR_ARGUMENT;
    Universe saved = *u;
    u->root = mask(coordinator(), u->root, u->level, north_west(u->level), north_west(u->level), &r, !inside);
    if (hl_memory_failed()) { *u = saved; ATOMIC_STORE(&e->abort_jobs, 0u); return GOL_ERROR_MEMORY; }
    hl_shrink(coordinator(), u);
    return GOL_OK;
}

// ---- Building moved cells -------------------------------------------------------------------

typedef struct MoveCtx {
    int op;          // TRANSFORM_* or -1 for a plain move
    Rect from;       // source rectangle (transforms)
    int64_t tx, ty;  // destination north-west corner (transforms)
} MoveCtx;

void edit_move_run(int64_t x, int64_t y, uint64_t length, void *p) {
    MoveCtx *m = p;
    if (m->op < 0) { load_run(x, y, length); return; }
    int64_t w = m->from.x1 - m->from.x0 + 1, h = m->from.y1 - m->from.y0 + 1;
    int64_t v = y - m->from.y0;
    for (uint64_t i = 0; i < length; ++i) {
        int64_t u = x + (int64_t)i - m->from.x0, nu, nv;
        switch (m->op) {
        case TRANSFORM_CW: nu = h - 1 - v; nv = u; break;
        case TRANSFORM_CCW: nu = v; nv = w - 1 - u; break;
        case TRANSFORM_FLIP_X: nu = w - 1 - u; nv = v; break;
        case TRANSFORM_FLIP_Y: nu = u; nv = h - 1 - v; break;
        default: nu = w - 1 - u; nv = h - 1 - v; break;
        }
        load_cell(m->tx + nu, m->ty + nv);
    }
}

// Builds the cells of `root` inside `r` moved by (dx, dy), or transformed into
// the rectangle at (tx, ty). Returns a held root (0 on failure, *status set).
static uint32_t build_moved(uint32_t root, uint32_t level, Rect r, int64_t dx, int64_t dy, MoveCtx *m, int *status) {
    *status = load_begin(FORMAT_RLE);
    if (*status) return 0;
    load_set_offset(dx, dy);
    *status = for_each_row(root, level, r.x0, r.y0, r.x1, r.y1, RUN_MOVE, m);
    if (!*status) *status = load_end();
    if (!*status) *status = load_status();
    if (*status) { load_cancel(); return 0; }
    uint32_t h = root_acquire_level(load_root(), load_root_level());
    load_cancel();
    if (!h) *status = GOL_ERROR_MEMORY;
    return h;
}

static bool held(uint32_t h) { return h && h < ROOT_SLOTS && engine()->root_count[h]; }

// The bounding box of a held root; false when it is empty.
bool edit_root_bounds(uint32_t handle, Rect *r) {
    if (!held(handle)) return false;
    Engine *e = engine();
    return hl_bounds(e->root_node[handle], e->root_level[handle], &r->x0, &r->y0, &r->x1, &r->y1);
}

// Pastes a held root moved by (dx, dy). COPY first clears `dest`.
int edit_paste(uint32_t handle, int64_t dx, int64_t dy, int mode, Rect dest) {
    Engine *e = engine();
    Rect src;
    if (!held(handle)) return GOL_ERROR_ARGUMENT;
    if (mode == PASTE_COPY && valid_rect(&dest)) {
        int s = edit_clear(dest, 1);
        if (s) return s;
    }
    if (!edit_root_bounds(handle, &src)) return GOL_OK;
    uint32_t moved = handle, owned = 0;
    if (dx || dy) {
        int status;
        MoveCtx m = { .op = -1 };
        owned = moved = build_moved(e->root_node[handle], e->root_level[handle], src, dx, dy, &m, &status);
        if (status) return status;
    }
    int s = apply(e->root_node[moved], e->root_level[moved], mode == PASTE_XOR ? COMBINE_XOR : COMBINE_OR);
    if (owned) root_release(owned);
    return s;
}

// The rectangle a transform turns `r` into: the same centre, with the shift
// rounded toward zero so that rotating back restores the original rectangle.
Rect edit_transform_rect(Rect r, int op) {
    if (op != TRANSFORM_CW && op != TRANSFORM_CCW) return r;
    int64_t w = r.x1 - r.x0 + 1, h = r.y1 - r.y0 + 1;
    Rect t;
    t.x0 = r.x0 + (w - h) / 2;
    t.y0 = r.y0 + (h - w) / 2;
    t.x1 = t.x0 + h - 1;
    t.y1 = t.y0 + w - 1;
    return t;
}

// Rotates or mirrors the cells inside `r`. The old rectangle is cleared and
// the transformed cells are OR-ed into the new one.
int edit_transform(Rect r, int op, Rect *out) {
    Engine *e = engine();
    if (!valid_rect(&r) || op < 0 || op > TRANSFORM_180) return GOL_ERROR_ARGUMENT;
    *out = edit_transform_rect(r, op);
    int64_t t0 = out->x0, t1 = out->y0;
    if (t0 <= -((int64_t)1 << 60) || out->x1 >= ((int64_t)1 << 60) || t1 <= -((int64_t)1 << 60) || out->y1 >= ((int64_t)1 << 60))
        return GOL_ERROR_TOO_LARGE;
    uint32_t clip = edit_clip(r);
    if (!clip) return GOL_ERROR_MEMORY;
    int status = GOL_OK;
    MoveCtx m = { .op = op, .from = r, .tx = out->x0, .ty = out->y0 };
    Rect live;
    uint32_t moved = 0;
    if (edit_root_bounds(clip, &live))
        moved = build_moved(e->root_node[clip], e->root_level[clip], live, 0, 0, &m, &status);
    if (!status) status = edit_clear(r, 1);
    if (!status && moved) status = apply(e->root_node[moved], e->root_level[moved], COMBINE_OR);
    if (moved) root_release(moved);
    root_release(clip);
    return status;
}

// ---- Random fill and soups (plan 9.4) ----------------------------------------------------------
//
// The seed is a 64-bit value (JS hashes the seed string with FNV-1a). It is
// expanded with SplitMix64 into the xoshiro256** state.

typedef struct Rng { uint64_t s[4]; } Rng;

static uint64_t splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }

static uint64_t rng_next(Rng *r) {
    uint64_t *s = r->s;
    uint64_t result = rotl(s[1] * 5, 7) * 9, t = s[1] << 17;
    s[2] ^= s[0]; s[3] ^= s[1]; s[1] ^= s[2]; s[0] ^= s[3];
    s[2] ^= t; s[3] = rotl(s[3], 45);
    return result;
}

void rng_seed(Rng *r, uint64_t seed) {
    for (int i = 0; i < 4; ++i) r->s[i] = splitmix64(&seed);
}

// The images of local cell (u, v) under the symmetry, in a w x h box.
static int orbit(int symmetry, int64_t u, int64_t v, int64_t w, int64_t h, int64_t out[8][2]) {
    int n = 0;
#define ADD(a, b) do { out[n][0] = (a); out[n][1] = (b); ++n; } while (0)
    ADD(u, v);
    switch (symmetry) {
    case SYMMETRY_C2: ADD(w - 1 - u, h - 1 - v); break;
    case SYMMETRY_C4: ADD(w - 1 - v, u); ADD(w - 1 - u, h - 1 - v); ADD(v, h - 1 - u); break;
    case SYMMETRY_D2: ADD(w - 1 - u, v); break;
    case SYMMETRY_D4: ADD(w - 1 - u, v); ADD(u, h - 1 - v); ADD(w - 1 - u, h - 1 - v); break;
    case SYMMETRY_D8:
        ADD(w - 1 - v, u); ADD(w - 1 - u, h - 1 - v); ADD(v, h - 1 - u);
        ADD(w - 1 - u, v); ADD(u, h - 1 - v); ADD(v, u); ADD(w - 1 - v, h - 1 - u);
        break;
    default: break;
    }
#undef ADD
    return n;
}

// Fills the rectangle with random cells (`density` / 2^32 alive), replacing
// its contents. C4 and D8 need a square: the rectangle is shrunk to one.
int edit_random(Rect r, uint32_t density, uint64_t seed, int symmetry) {
    if (!valid_rect(&r) || symmetry < 0 || symmetry > SYMMETRY_D8) return GOL_ERROR_ARGUMENT;
    int64_t w = r.x1 - r.x0 + 1, h = r.y1 - r.y0 + 1;
    if (symmetry == SYMMETRY_C4 || symmetry == SYMMETRY_D8) {
        if (w > h) w = h; else h = w;
        r.x1 = r.x0 + w - 1; r.y1 = r.y0 + h - 1;
    }
    if ((uint64_t)w * (uint64_t)h > ((uint64_t)1 << 32)) return GOL_ERROR_TOO_LARGE;
    Rng rng;
    rng_seed(&rng, seed);
    int status = load_begin(FORMAT_RLE);
    if (status) return status;
    uint64_t threshold = density == 0xffffffffu ? ((uint64_t)1 << 32) : density;
    int64_t img[8][2];
    for (int64_t v = 0; v < h && !load_status(); ++v) {
        for (int64_t u = 0; u < w; ++u) {
            int n = orbit(symmetry, u, v, w, h, img);
            // Only the orbit's first cell in raster order draws a value.
            bool first = true;
            for (int i = 1; i < n && first; ++i)
                if (img[i][1] < v || (img[i][1] == v && img[i][0] < u)) first = false;
            if (!first) continue;
            if ((rng_next(&rng) >> 32) >= threshold) continue;
            for (int i = 0; i < n; ++i) load_cell(r.x0 + img[i][0], r.y0 + img[i][1]);
        }
    }
    status = load_end();
    if (!status) status = load_status();
    if (status) { load_cancel(); return status; }
    uint32_t filled = root_acquire_level(load_root(), load_root_level());
    load_cancel();
    if (!filled) return GOL_ERROR_MEMORY;
    status = edit_clear(r, 1);
    if (!status) status = apply(engine()->root_node[filled], engine()->root_level[filled], COMBINE_OR);
    root_release(filled);
    return status;
}

// ---- Cell lists (paste preview) ------------------------------------------------------------

typedef struct ListCtx { int32_t *out; uint32_t count, max; int64_t x0, y0; } ListCtx;

void edit_list_run(int64_t x, int64_t y, uint64_t length, void *p) {
    ListCtx *c = p;
    for (uint64_t i = 0; i < length; ++i) {
        if (c->count < c->max) {
            c->out[2 * c->count] = (int32_t)(x + (int64_t)i - c->x0);
            c->out[2 * c->count + 1] = (int32_t)(y - c->y0);
        }
        ++c->count;
    }
}

// Writes the live cells of a held root as (x, y) i32 pairs relative to its
// bounding box into `out`; returns the cell count (may exceed `max`).
uint32_t edit_cell_list(uint32_t handle, int32_t *out, uint32_t max) {
    Rect b;
    if (!edit_root_bounds(handle, &b)) return 0;
    if (b.x1 - b.x0 > 0x7fffffff || b.y1 - b.y0 > 0x7fffffff) return 0xffffffffu;
    ListCtx c = { out, 0, max, b.x0, b.y0 };
    Engine *e = engine();
    if (for_each_row(e->root_node[handle], e->root_level[handle], b.x0, b.y0, b.x1, b.y1, RUN_LIST, &c)) return 0xffffffffu;
    return c.count;
}
