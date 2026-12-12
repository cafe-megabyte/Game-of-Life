// Megacells (plan 7): Adam P. Goucher's p1 megacell (p1megacell.rle, 2008).
//
// Geometry, derived from the RLE in the milestone 5 spike and locked down by
// tests/core-check.c:
//
//   - The template's cells lie in [0, 32769]^2 with its top-left cell at
//     (0, 0). Megacells repeat every 32768 cells in x and in y: the lattice is
//     axis-aligned (the diamond drawing sits inside the tile), so megacell
//     (i, j) stands for cell (i, j) of the meta pattern and occupies the
//     cells from (32768 i, 32768 j). The two-cell overhang to the east and
//     south lands in the neighbouring tiles.
//   - One meta generation (a megatick) is 2^24 generations.
//   - Lookup table: slot k (0..511) is the eater whose bounding box starts at
//     (8230 + 12k, 21943 + 12k); with the cell (x, y + 3) it is intact and
//     the megacell is ON in the next megatick when the neighbourhood index
//     is k, without it the eater is damaged and the result is OFF.
//   - State boats: slot s (0..8) at (16931 + 344 s, 30116 - 344 s), cells
//     (0,1) (1,0) (1,2) (2,0) (2,1). Slot 8 is the megacell's own state;
//     slot s < 8 holds the neighbour in direction SE, E, NE, N, NW, W, SW, S
//     (s = 0..7). The index is the sum of 2^s over the ON slots.
//   - At every megatick boundary the boats hold the current states, so a
//     megafied universe built from the template is a valid state at any
//     boundary.
//
// The state display: an ON megacell shows a filled diamond (about 261,000
// cells of still lifes). The circuitry draws the fill of the next state
// between about 557,000 and 754,000 generations into each megatick, so at a
// boundary the natural fill shows the current state. The template has no
// fill, and a few thousand of its cells differ from the natural boundary
// state too. The display file (megacell-display.rle, derived at build time by
// build-support/tools/megacell-display.c) holds, per own state, the XOR of a
// natural boundary tile with the rebuilt one. The deltas are the same for
// every tile and every megatick; the lookup table's eater boxes are left out
// of them, as they depend on the rule. With them a rebuild is the natural
// boundary state, so the display stays in step with the states.
//
// Megafying builds every tile from the programmed template plus the boats of
// its 3x3 neighbourhood. The tiles are Hashlife nodes of level 15; the up to
// 512 boat variants (times the 16 overhang combinations at the region's edge)
// are built once per call, and runs of all-OFF tiles share their subtrees.
#include "engine.h"

#define MEGA_LEVEL 15u
#define MEGA_SIZE ((int64_t)1 << MEGA_LEVEL)

static const int16_t mega_boat[5][2] = {{0, 1}, {1, 0}, {1, 2}, {2, 0}, {2, 1}};
static const int8_t mega_dir[8][2] = {{1, 1}, {1, 0}, {1, -1}, {0, -1}, {-1, -1}, {-1, 0}, {-1, 1}, {0, 1}};

GOL_INLINE int64_t mega_slot_x(uint32_t k) { return 8230 + 12 * (int64_t)k; }
GOL_INLINE int64_t mega_slot_y(uint32_t k) { return 21943 + 12 * (int64_t)k; }
GOL_INLINE int64_t mega_boat_x(uint32_t s) { return 16931 + 344 * (int64_t)s; }
GOL_INLINE int64_t mega_boat_y(uint32_t s) { return 30116 - 344 * (int64_t)s; }

// Held roots: the template's four level-15 pieces (A at the tile, B, C, D
// the overhang into the east, south and south-east tiles) and A programmed
// for `mega_rule`.
static uint32_t mega_piece[4], mega_programmed;
static Rule mega_rule;
// Held display deltas for OFF and ON tiles (0 until loaded), and the probe:
// a block of the fill that, outside the switch, shows the displayed state.
static uint32_t mega_delta[2];
static const int16_t mega_probe[4][2] = {{16170, 16398}, {16171, 16398}, {16170, 16399}, {16171, 16399}};

// Cells of a level-15 tile node in tile coordinates (0..32767).
GOL_INLINE int tile_get(uint32_t node, int64_t x, int64_t y) {
    return hl_get_cell(node, MEGA_LEVEL, x - MEGA_SIZE / 2, y - MEGA_SIZE / 2);
}
GOL_INLINE uint32_t tile_set(Worker *w, uint32_t node, int64_t x, int64_t y, int value) {
    return hl_set_cell(w, node, MEGA_LEVEL, x - MEGA_SIZE / 2, y - MEGA_SIZE / 2, value);
}

// The aligned node of level `target` whose north-west cell is (x, y), or the
// empty node outside the root.
static uint32_t node_at_cell(uint32_t root, uint32_t level, int64_t x, int64_t y, uint32_t target) {
    int64_t h = (int64_t)1 << (level - 1);
    if (x < -h || y < -h || x >= h || y >= h) return hl_empty(target);
    uint64_t ux = (uint64_t)(x + h), uy = (uint64_t)(y + h);
    uint32_t i = root;
    for (uint32_t l = level; l > target; --l) {
        uint32_t q = (uint32_t)(((uy >> (l - 1)) & 1) * 2 + ((ux >> (l - 1)) & 1));
        i = node_at(i)->child[q];
    }
    return i;
}

static void mega_release(void) {
    for (int p = 0; p < 4; ++p) { root_release(mega_piece[p]); mega_piece[p] = 0; }
    root_release(mega_programmed);
    mega_programmed = 0;
}

static bool eater_at(uint32_t a, uint32_t k, bool intact) {
    int64_t x = mega_slot_x(k), y = mega_slot_y(k);
    static const int8_t cells[5][2] = {{2, 0}, {3, 0}, {2, 1}, {0, 2}, {2, 2}};
    for (int c = 0; c < 5; ++c) if (!tile_get(a, x + cells[c][0], y + cells[c][1])) return false;
    return tile_get(a, x + 1, y + 3) && tile_get(a, x, y + 3) == (int)intact;
}

// Takes the template from a held root (loaded with its top-left at (0, 0))
// and checks the landmarks: the lookup table programmed for Life, and no
// boats.
int mega_set_template(uint32_t handle) {
    Engine *e = engine();
    if (!handle || handle >= ROOT_SLOTS || !e->root_count[handle]) return GOL_ERROR_ARGUMENT;
    Worker *c = coordinator();
    uint32_t root = e->root_node[handle], level = e->root_level[handle];
    while (level < MEGA_LEVEL + 2) { root = hl_expand(c, root, level); ++level; }
    uint32_t piece[4];
    for (int p = 0; p < 4; ++p) piece[p] = node_at_cell(root, level, (p & 1) * MEGA_SIZE, (p >> 1) * MEGA_SIZE, MEGA_LEVEL);
    if (hl_memory_failed()) return GOL_ERROR_MEMORY;
    Rule life = rule_life();
    for (uint32_t k = 0; k < 512; ++k) {
        uint32_t n = (uint32_t)__builtin_popcount(k & 255);
        bool on = (k & 256) ? (life.survive >> n) & 1 : (life.birth >> n) & 1;
        if (!eater_at(piece[0], k, on)) return GOL_ERROR_FORMAT;
    }
    for (uint32_t s = 0; s < 9; ++s)
        for (int b = 0; b < 5; ++b)
            if (tile_get(piece[0], mega_boat_x(s) + mega_boat[b][0], mega_boat_y(s) + mega_boat[b][1])) return GOL_ERROR_FORMAT;
    mega_release();
    for (int p = 0; p < 4; ++p) mega_piece[p] = root_acquire_level(piece[p], MEGA_LEVEL);
    return GOL_OK;
}

bool mega_ready(void) { return mega_piece[0] != 0; }

GOL_INLINE bool tile_shows(uint32_t tile) {
    for (int c = 0; c < 4; ++c) if (!tile_get(tile, mega_probe[c][0], mega_probe[c][1])) return false;
    return true;
}

// Takes the display deltas from a held root (megacell-display.rle): the OFF
// delta in the tile at (0, 0), the ON delta in the tile at (32768, 0). The
// landmark: the ON delta adds the probe block, the OFF one does not.
int mega_set_display(uint32_t handle) {
    Engine *e = engine();
    if (!handle || handle >= ROOT_SLOTS || !e->root_count[handle]) return GOL_ERROR_ARGUMENT;
    Worker *c = coordinator();
    uint32_t root = e->root_node[handle], level = e->root_level[handle];
    while (level < MEGA_LEVEL + 2) { root = hl_expand(c, root, level); ++level; }
    uint32_t off = node_at_cell(root, level, 0, 0, MEGA_LEVEL), on = node_at_cell(root, level, MEGA_SIZE, 0, MEGA_LEVEL);
    if (hl_memory_failed()) return GOL_ERROR_MEMORY;
    if (!tile_shows(on) || !hl_population(off, MEGA_LEVEL)) return GOL_ERROR_FORMAT;
    for (int p = 0; p < 4; ++p) if (tile_get(off, mega_probe[p][0], mega_probe[p][1])) return GOL_ERROR_FORMAT;
    for (int s = 0; s < 2; ++s) root_release(mega_delta[s]);
    mega_delta[0] = root_acquire_level(off, MEGA_LEVEL);
    mega_delta[1] = root_acquire_level(on, MEGA_LEVEL);
    return GOL_OK;
}

bool mega_display_ready(void) { return mega_delta[0] != 0; }

// The rules a megacell can run: two states, Moore neighbourhood, infinite
// plane (B0 is refused by the parser).
bool mega_rule_ok(const Rule *r) { return r->topology == TOPOLOGY_INFINITE && !(r->birth & 1u); }

static int mega_program(const Rule *r) {
    Engine *e = engine();
    if (!mega_ready()) return GOL_ERROR_ARGUMENT;
    if (!mega_rule_ok(r)) return GOL_ERROR_RULE;
    if (mega_programmed && rule_equal(r, &mega_rule)) return GOL_OK;
    Worker *c = coordinator();
    uint32_t a = e->root_node[mega_piece[0]];
    for (uint32_t k = 0; k < 512; ++k) {
        uint32_t n = (uint32_t)__builtin_popcount(k & 255);
        bool on = (k & 256) ? (r->survive >> n) & 1 : (r->birth >> n) & 1;
        a = tile_set(c, a, mega_slot_x(k), mega_slot_y(k) + 3, on);
    }
    if (hl_memory_failed()) return GOL_ERROR_MEMORY;
    root_release(mega_programmed);
    mega_programmed = root_acquire_level(a, MEGA_LEVEL);
    mega_rule = *r;
    return GOL_OK;
}

// ---- Megafying ---------------------------------------------------------------------

typedef struct Build {
    Worker *w;
    uint32_t meta, meta_level;          // the meta pattern (plain cells)
    int64_t i0, j0, i1, j1;             // megacells present
    uint32_t pieces[4];                 // programmed A, B, C, D
    uint32_t display[2];                // display deltas (OFF, ON), or 0
    uint32_t *memo;                     // 2^13 tiles: 9 boat bits, 4 presence bits
    uint32_t uniform[MAX_LEVEL + 1];    // interior all-OFF nodes per level
} Build;

static int meta_cell(const Build *b, int64_t i, int64_t j) { return hl_get_cell(b->meta, b->meta_level, i, j); }

// Any live cell of a node (north-west cell at (ox, oy)) in [x0, x1] x [y0, y1]?
static bool any_in(uint32_t node, uint32_t level, int64_t ox, int64_t oy, int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    int64_t size = (int64_t)1 << level;
    if (!hl_population(node, level) || ox > x1 || oy > y1 || ox + size <= x0 || oy + size <= y0) return false;
    if (ox >= x0 && oy >= y0 && ox + size - 1 <= x1 && oy + size - 1 <= y1) return true;
    if (level == LEAF_LEVEL) {
        const uint16_t *row = leaf_at(node)->row;
        for (int r = 0; r < 16; ++r) {
            if (oy + r < y0 || oy + r > y1) continue;
            for (int c = 0; c < 16; ++c)
                if ((row[r] >> c) & 1 && ox + c >= x0 && ox + c <= x1) return true;
        }
        return false;
    }
    const Node *n = node_at(node);
    int64_t h = size / 2;
    return any_in(n->child[0], level - 1, ox, oy, x0, y0, x1, y1) || any_in(n->child[1], level - 1, ox + h, oy, x0, y0, x1, y1) ||
           any_in(n->child[2], level - 1, ox, oy + h, x0, y0, x1, y1) || any_in(n->child[3], level - 1, ox + h, oy + h, x0, y0, x1, y1);
}

static bool meta_any(const Build *b, int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    int64_t h = (int64_t)1 << (b->meta_level - 1);
    return any_in(b->meta, b->meta_level, -h, -h, x0, y0, x1, y1);
}

GOL_INLINE bool present(const Build *b, int64_t i, int64_t j) { return i >= b->i0 && i <= b->i1 && j >= b->j0 && j <= b->j1; }

static uint32_t tile_node(Build *b, uint32_t key) {
    if (b->memo[key]) return b->memo[key];
    uint32_t boats = key & 511, presence = key >> 9;
    uint32_t t = hl_empty(MEGA_LEVEL);
    if (presence & 1) {
        uint32_t a = b->pieces[0];
        for (uint32_t s = 0; s < 9; ++s)
            if (boats >> s & 1)
                for (int c = 0; c < 5; ++c)
                    a = tile_set(b->w, a, mega_boat_x(s) + mega_boat[c][0], mega_boat_y(s) + mega_boat[c][1], 1);
        // The natural boundary state of the tile, display fill included.
        if (b->display[0]) a = combine(b->w, a, b->display[boats >> 8 & 1], MEGA_LEVEL, COMBINE_XOR);
        t = a;
    }
    for (int p = 1; p < 4; ++p) if (presence >> p & 1) t = hl_or(b->w, t, b->pieces[p], MEGA_LEVEL);
    return b->memo[key] = t;
}

static uint32_t tile_at(Build *b, int64_t i, int64_t j) {
    uint32_t presence = (uint32_t)present(b, i, j) | (uint32_t)present(b, i - 1, j) << 1 |
                        (uint32_t)present(b, i, j - 1) << 2 | (uint32_t)present(b, i - 1, j - 1) << 3;
    uint32_t boats = 0;
    if (presence & 1) {
        boats = (uint32_t)meta_cell(b, i, j) << 8;
        for (uint32_t s = 0; s < 8; ++s) boats |= (uint32_t)meta_cell(b, i + mega_dir[s][0], j + mega_dir[s][1]) << s;
    }
    return tile_node(b, presence << 9 | boats);
}

// The node of `level` whose north-west tile is (ti, tj).
static uint32_t build_rec(Build *b, uint32_t level, int64_t ti, int64_t tj) {
    int64_t n = (int64_t)1 << (level - MEGA_LEVEL);
    // Tiles with content: the region plus the overhang column and row.
    if (ti > b->i1 + 1 || tj > b->j1 + 1 || ti + n - 1 < b->i0 || tj + n - 1 < b->j0) return hl_empty(level);
    bool interior = ti - 1 >= b->i0 && tj - 1 >= b->j0 && ti + n - 1 <= b->i1 && tj + n - 1 <= b->j1;
    if (interior && level > MEGA_LEVEL && !meta_any(b, ti - 1, tj - 1, ti + n, tj + n)) {
        if (!b->uniform[level]) {
            uint32_t u = tile_node(b, 15u << 9);
            for (uint32_t l = MEGA_LEVEL + 1; l <= level; ++l) {
                if (!b->uniform[l]) b->uniform[l] = hl_node(b->w, u, u, u, u, l);
                u = b->uniform[l];
            }
        }
        return b->uniform[level];
    }
    if (level == MEGA_LEVEL) return tile_at(b, ti, tj);
    int64_t h = n / 2;
    uint32_t nw = build_rec(b, level - 1, ti, tj), ne = build_rec(b, level - 1, ti + h, tj);
    uint32_t sw = build_rec(b, level - 1, ti, tj + h), se = build_rec(b, level - 1, ti + h, tj + h);
    return hl_node(b->w, nw, ne, sw, se, level);
}

// Replaces the universe with megacells (i0..i1) x (j0..j1) running the meta
// pattern of the held root `meta` under `rule`. The generation is unchanged.
int mega_build(uint32_t meta, const Rule *rule, int64_t i0, int64_t j0, int64_t i1, int64_t j1) {
    Engine *e = engine();
    if (!meta || meta >= ROOT_SLOTS || !e->root_count[meta] || i0 > i1 || j0 > j1) return GOL_ERROR_ARGUMENT;
    // Coordinates must stay inside i64 cells.
    const int64_t limit = (int64_t)1 << 44;
    if (i0 < -limit || j0 < -limit || i1 >= limit || j1 >= limit) return GOL_ERROR_TOO_LARGE;
    int status = mega_program(rule);
    if (status) return status;
    if (e->scratch_bytes < 8192 * 4) return GOL_ERROR_MEMORY;
    Build *b = (Build *)mem_at(e->scratch_offset);  // scratch: Build, then the tile memo
    gol_memset(b, 0, sizeof *b);
    b->w = coordinator();
    b->meta = e->root_node[meta]; b->meta_level = e->root_level[meta];
    b->i0 = i0; b->j0 = j0; b->i1 = i1; b->j1 = j1;
    b->pieces[0] = e->root_node[mega_programmed];
    for (int p = 1; p < 4; ++p) b->pieces[p] = e->root_node[mega_piece[p]];
    if (mega_delta[0]) for (int s = 0; s < 2; ++s) b->display[s] = e->root_node[mega_delta[s]];
    b->memo = (uint32_t *)mem_at(GOL_ALIGN_UP(e->scratch_offset + sizeof *b, 64));
    gol_memset(b->memo, 0, 8192 * 4);
    // A root that holds tiles i0 .. i1 + 1 in both axes, centred on 0.
    uint32_t level = MEGA_LEVEL + 1;
    for (;;) {
        int64_t half = (int64_t)1 << (level - MEGA_LEVEL - 1);
        if (i0 >= -half && j0 >= -half && i1 + 1 < half && j1 + 1 < half) break;
        ++level;
    }
    int64_t corner = -((int64_t)1 << (level - MEGA_LEVEL - 1));
    uint32_t root = build_rec(b, level, corner, corner);
    if (hl_memory_failed()) return GOL_ERROR_MEMORY;
    Universe *u = &e->universe;
    u->root = root; u->level = level;
    hl_shrink(b->w, u);
    return GOL_OK;
}

// ---- Reading the meta states ------------------------------------------------------------

typedef struct Read {
    Worker *w;
    uint32_t *keys, *values, mask;      // open addressing: node index -> result
    bool shown;                         // read the display fill instead of the state boats
} Read;

GOL_INLINE bool tile_on(uint32_t tile) {
    for (int c = 0; c < 5; ++c)
        if (!tile_get(tile, mega_boat_x(8) + mega_boat[c][0], mega_boat_y(8) + mega_boat[c][1])) return false;
    return true;
}

// Universe nodes of level >= 19 map to meta nodes of level >= 4 (leaves:
// 16 x 16 megacells). Results are memoized by node index, so repeated
// subtrees cost once.
static uint32_t read_rec(Read *r, uint32_t node, uint32_t level) {
    uint32_t mlevel = level - MEGA_LEVEL;
    if (!hl_population(node, level)) return hl_empty(mlevel);
    uint32_t slot = (node * 0x9e3779b1u) & r->mask;
    while (r->keys[slot]) {
        if (r->keys[slot] == node) return r->values[slot];
        slot = (slot + 1) & r->mask;
    }
    uint32_t result;
    if (mlevel == LEAF_LEVEL) {
        uint16_t rows[16] = {0};
        for (uint32_t ty = 0; ty < 16; ++ty)
            for (uint32_t tx = 0; tx < 16; ++tx) {
                uint32_t t = node_at_cell(node, level, (int64_t)tx * MEGA_SIZE - ((int64_t)1 << (level - 1)),
                                          (int64_t)ty * MEGA_SIZE - ((int64_t)1 << (level - 1)), MEGA_LEVEL);
                if (hl_population(t, MEGA_LEVEL) && (r->shown ? tile_shows(t) : tile_on(t))) rows[ty] |= (uint16_t)(1u << tx);
            }
        result = hl_leaf(r->w, rows);
    } else {
        const Node *n = node_at(node);
        uint32_t c[4];
        for (int q = 0; q < 4; ++q) c[q] = read_rec(r, n->child[q], level - 1);
        result = hl_node(r->w, c[0], c[1], c[2], c[3], mlevel);
    }
    // A full table only loses memoization, never correctness.
    uint32_t used = 0;
    slot = (node * 0x9e3779b1u) & r->mask;
    while (r->keys[slot] && used++ < 64) slot = (slot + 1) & r->mask;
    if (!r->keys[slot]) { r->keys[slot] = node; r->values[slot] = result; }
    return result;
}

// The meta pattern of a held root (or the universe for handle 0) as a held
// root: megacell (i, j) becomes cell (i, j). From the state boats (`shown`
// false) it is valid at megatick boundaries; from the display fill (true) it
// is the state the diamonds show, valid outside the switch (see above): the
// next state from about 754,000 generations into a megatick.
uint32_t mega_read_ex(uint32_t handle, bool shown) {
    Engine *e = engine();
    uint32_t root = e->universe.root, level = e->universe.level;
    if (handle) {
        if (handle >= ROOT_SLOTS || !e->root_count[handle]) return 0;
        root = e->root_node[handle]; level = e->root_level[handle];
    }
    Worker *c = coordinator();
    while (level < MEGA_LEVEL + LEAF_LEVEL + 2) { root = hl_expand(c, root, level); ++level; }
    Read r;
    r.w = c;
    r.shown = shown;
    // At most 2^20 entries (8 MiB): the table is cleared at every boundary.
    uint64_t entries = e->scratch_bytes / 8;
    uint32_t cap = 1;
    while ((uint64_t)cap * 2 <= entries && cap < (1u << 20)) cap *= 2;
    r.keys = (uint32_t *)mem_at(e->scratch_offset);
    r.values = r.keys + cap;
    r.mask = cap - 1;
    gol_memset(r.keys, 0, (uint64_t)cap * 4);
    uint32_t meta = read_rec(&r, root, level);
    if (hl_memory_failed()) return 0;
    return root_acquire_level(meta, level - MEGA_LEVEL);
}

uint32_t mega_read(uint32_t handle) { return mega_read_ex(handle, false); }
