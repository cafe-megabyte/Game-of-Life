// Raster engine (plan 6.3) for torus and bounded grids.
//
// The grid comes from the rule's Golly suffix (rules.c): ":T80,60" is a torus,
// ":P80,60" a bounded plane, W x H cells with the top-left cell at
// (-floor(W/2), -floor(H/2)) as in Golly. Sizes are arbitrary up to
// RASTER_MAX_SIDE.
//
// Storage: the 16x16 tiles that cover the grid, aligned like Hashlife leaves
// (so loading and storing copy whole leaves), in two buffers (ping-pong) plus
// one "changed in the last pass" flag per tile. Cells of edge tiles that lie
// outside the grid are kept dead.
//
// A pass advances every tile by g <= 8 generations: its 32x32 window (8 cells
// of each neighbour) goes through the shared SIMD kernel and the centre 16x16
// is kept. Interior tiles (window inside the grid) build the window from
// their 3x3 neighbour tiles and are skipped when none of those changed in the
// previous pass; that is exact while g and the rule stay the same (everything
// is recomputed otherwise). Edge tiles build the window cell by cell: wrapped
// on a torus, dead outside a bounded plane (cleared after every generation).
//
// The quadtree stays the source of truth for everything else (rendering,
// editing, files, history): a step reloads the raster if the universe or the
// rule changed since the last step, and stores the result as the new universe
// root. Cells outside the grid are discarded by the first step.
//
// Deviation from the plan (docs/NOTES.md): the raster runs on the coordinator,
// not on the work-stealing pool; there is no GPU raster and no automatic
// engine selection yet. The unbounded plane always uses Hashlife.
#include "engine.h"
#include "kernel_simd.h"

typedef struct RasterTile { uint16_t row[16]; } RasterTile;

typedef struct RasterGrid {
    int64_t x0, y0, x1, y1;   // grid cells [x0, x1) x [y0, y1)
    int64_t tx0, ty0;         // first tile (tile coordinates = cells / 16)
    int64_t tw, th;           // tiles per axis
    bool torus;
} RasterGrid;

static RasterTile *raster_tiles(uint32_t buffer) {
    return (RasterTile *)mem_at(engine()->raster_offset + (uint64_t)buffer * RASTER_MAX_TILES * sizeof(RasterTile));
}
static uint8_t *raster_flags(uint32_t buffer) {
    return mem_at(engine()->raster_offset + 2ull * RASTER_MAX_TILES * sizeof(RasterTile) + (uint64_t)buffer * RASTER_MAX_TILES);
}

static int64_t floor_div16(int64_t v) { return v >= 0 ? v / 16 : -((15 - v) / 16); }
static int64_t wrap(int64_t v, int64_t lo, int64_t size) { int64_t m = (v - lo) % size; return lo + (m < 0 ? m + size : m); }

static RasterGrid raster_grid(void) {
    const Rule *r = &engine()->rule;
    RasterGrid g;
    g.x0 = -(int64_t)(r->width / 2); g.y0 = -(int64_t)(r->height / 2);
    g.x1 = g.x0 + r->width;          g.y1 = g.y0 + r->height;
    g.tx0 = floor_div16(g.x0);       g.ty0 = floor_div16(g.y0);
    g.tw = floor_div16(g.x1 - 1) - g.tx0 + 1;
    g.th = floor_div16(g.y1 - 1) - g.ty0 + 1;
    g.torus = r->topology == TOPOLOGY_TORUS;
    return g;
}

bool raster_active(void) { return engine()->rule.topology != TOPOLOGY_INFINITE; }

// Bits b of a run of `n` cells starting at x that lie in [lo, hi).
static uint32_t range_bits(int64_t x, int n, int64_t lo, int64_t hi) {
    int64_t a = lo - x, b = hi - x;
    if (a < 0) a = 0;
    if (b > n) b = n;
    if (a >= b) return 0;
    uint64_t bits = ((1ull << (b - a)) - 1) << a;
    return (uint32_t)bits;
}

// The smallest universe level whose square contains every tile.
static uint32_t raster_level(const RasterGrid *g) {
    int64_t reach = -16 * g->tx0, r;
    if ((r = 16 * (g->tx0 + g->tw)) > reach) reach = r;
    if ((r = -16 * g->ty0) > reach) reach = r;
    if ((r = 16 * (g->ty0 + g->th)) > reach) reach = r;
    uint32_t level = 6;
    while (((int64_t)1 << (level - 1)) < reach) ++level;
    return level;
}

// The rows of the leaf at the 16-aligned cell (x, y), or 0 when it is empty.
static const uint16_t *leaf_rows_at(uint32_t root, uint32_t level, int64_t x, int64_t y) {
    uint64_t h = (uint64_t)1 << (level - 1);
    if (x < -(int64_t)h || x >= (int64_t)h || y < -(int64_t)h || y >= (int64_t)h) return 0;
    uint64_t ux = (uint64_t)x + h, uy = (uint64_t)y + h;
    uint32_t i = root;
    for (uint32_t l = level; l > LEAF_LEVEL; --l) {
        if (!(node_at(i)->pop_level & POP_MASK)) return 0;
        uint32_t q = (uint32_t)(((uy >> (l - 1)) & 1) * 2 + ((ux >> (l - 1)) & 1));
        i = node_at(i)->child[q];
    }
    return leaf_at(i)->row;
}

static void raster_load(const RasterGrid *g) {
    Engine *e = engine();
    RasterTile *t = raster_tiles(e->raster_cur);
    for (int64_t ty = 0; ty < g->th; ++ty)
        for (int64_t tx = 0; tx < g->tw; ++tx) {
            int64_t cx = 16 * (g->tx0 + tx), cy = 16 * (g->ty0 + ty);
            const uint16_t *rows = leaf_rows_at(e->universe.root, e->universe.level, cx, cy);
            RasterTile *d = &t[ty * g->tw + tx];
            uint32_t columns = range_bits(cx, 16, g->x0, g->x1);
            for (int r = 0; r < 16; ++r)
                d->row[r] = rows && cy + r >= g->y0 && cy + r < g->y1 ? (uint16_t)(rows[r] & columns) : 0;
        }
    e->raster_dirty = 1;
}

static uint32_t store_rec(Worker *w, const RasterGrid *g, uint32_t level, int64_t x, int64_t y) {
    int64_t size = (int64_t)1 << level;
    int64_t bx0 = 16 * g->tx0, by0 = 16 * g->ty0, bx1 = 16 * (g->tx0 + g->tw), by1 = 16 * (g->ty0 + g->th);
    if (x >= bx1 || y >= by1 || x + size <= bx0 || y + size <= by0) return hl_empty(level);
    if (level == LEAF_LEVEL)
        return hl_leaf(w, raster_tiles(engine()->raster_cur)[((y - by0) / 16) * g->tw + (x - bx0) / 16].row);
    int64_t half = size / 2;
    uint32_t nw = store_rec(w, g, level - 1, x, y), ne = store_rec(w, g, level - 1, x + half, y);
    uint32_t sw = store_rec(w, g, level - 1, x, y + half), se = store_rec(w, g, level - 1, x + half, y + half);
    return hl_node(w, nw, ne, sw, se, level);
}

// One grid cell as seen from (x, y): wrapped on a torus, dead outside a plane.
static uint32_t grid_cell(const RasterGrid *g, const RasterTile *t, int64_t x, int64_t y) {
    if (x < g->x0 || x >= g->x1 || y < g->y0 || y >= g->y1) {
        if (!g->torus) return 0;
        x = wrap(x, g->x0, g->x1 - g->x0);
        y = wrap(y, g->y0, g->y1 - g->y0);
    }
    const RasterTile *tile = &t[(floor_div16(y) - g->ty0) * g->tw + (floor_div16(x) - g->tx0)];
    return (tile->row[y & 15] >> (x & 15)) & 1u;
}

static bool neighbourhood_changed(const RasterGrid *g, const uint8_t *flags, int64_t tx, int64_t ty) {
    for (int64_t y = ty - 1; y <= ty + 1; ++y)
        for (int64_t x = tx - 1; x <= tx + 1; ++x)
            if (x >= 0 && y >= 0 && x < g->tw && y < g->th && flags[y * g->tw + x]) return true;
    return false;
}

static void raster_pass(const RasterGrid *g, uint32_t gens) {
    Engine *e = engine();
    const KernelRule *rule = &e->kernel_rule;
    const RasterTile *src = raster_tiles(e->raster_cur);
    RasterTile *dst = raster_tiles(1 - e->raster_cur);
    const uint8_t *changed = raster_flags(e->raster_cur);
    uint8_t *next_changed = raster_flags(1 - e->raster_cur);
    bool all = e->raster_dirty || e->raster_gens != gens;
    for (int64_t ty = 0; ty < g->th; ++ty)
        for (int64_t tx = 0; tx < g->tw; ++tx) {
            int64_t index = ty * g->tw + tx;
            const RasterTile *mid = &src[index];
            int64_t wx = 16 * (g->tx0 + tx) - 8, wy = 16 * (g->ty0 + ty) - 8;  // window origin
            bool interior = wx >= g->x0 && wx + 32 <= g->x1 && wy >= g->y0 && wy + 32 <= g->y1;
            if (interior && !all && !neighbourhood_changed(g, changed, tx, ty)) {
                dst[index] = *mid;
                next_changed[index] = 0;
                continue;
            }
            uint32_t rows[32] __attribute__((aligned(16)));
            uint32_t mask[32] __attribute__((aligned(16)));
            if (interior) {
                // Rows 0..7 from the tile row above, 8..23 from this one,
                // 24..31 from the one below; bits likewise by column.
                for (int w = 0; w < 32; ++w) {
                    int64_t y = ty + (w < 8 ? -1 : w < 24 ? 0 : 1);
                    int r = (w + 8) & 15;
                    const RasterTile *row = &src[y * g->tw];
                    rows[w] = ((uint32_t)row[tx - 1].row[r] >> 8) | ((uint32_t)row[tx].row[r] << 8) |
                              (((uint32_t)row[tx + 1].row[r] & 0xffu) << 24);
                    mask[w] = 0xffffffffu;
                }
            } else {
                for (int w = 0; w < 32; ++w) {
                    uint32_t bits = 0;
                    for (int b = 0; b < 32; ++b) bits |= grid_cell(g, src, wx + b, wy + w) << b;
                    rows[w] = bits;
                    mask[w] = g->torus || (wy + w >= g->y0 && wy + w < g->y1) ? range_bits(wx, 32, g->torus ? wx : g->x0, g->torus ? wx + 32 : g->x1) : 0;
                }
            }
            v4u v[8], m[8];
            __builtin_memcpy(v, rows, sizeof v);
            __builtin_memcpy(m, mask, sizeof m);
            for (uint32_t i = 0; i < gens; ++i) {
                kernel_generation(v, 8, rule);
                if (!interior && !g->torus) for (int j = 0; j < 8; ++j) v[j] &= m[j];
            }
            RasterTile out;
            for (int j = 0; j < 4; ++j) {
                v4u centre = (v[2 + j] >> 8) & 0xffffu;
                for (int q = 0; q < 4; ++q) out.row[4 * j + q] = (uint16_t)centre[q];
            }
            if (!interior) {
                // Cells of the tile outside the grid stay dead.
                uint32_t columns = range_bits(wx + 8, 16, g->x0, g->x1);
                for (int r = 0; r < 16; ++r)
                    out.row[r] = wy + 8 + r >= g->y0 && wy + 8 + r < g->y1 ? (uint16_t)(out.row[r] & columns) : 0;
            }
            next_changed[index] = (uint8_t)(__builtin_memcmp(out.row, mid->row, sizeof out.row) != 0);
            dst[index] = out;
        }
    e->raster_cur = 1 - e->raster_cur;
    e->raster_dirty = 0;
    e->raster_gens = gens;
}

// Advances the universe by 2^k generations on the raster. On memory failure
// the universe is unchanged and the raster is reloaded by the next step.
int raster_step(uint32_t k) {
    Engine *e = engine();
    if (!raster_active() || k > 40) return GOL_ERROR_ARGUMENT;
    coord_enter();
    RasterGrid g = raster_grid();
    Universe *u = &e->universe;
    if (e->raster_root != u->root || e->raster_level != u->level || e->raster_epoch != e->rule_epoch) {
        raster_load(&g);
        e->raster_epoch = e->rule_epoch;
    }
    for (uint64_t left = (uint64_t)1 << k; left;) {
        uint32_t step = left >= 8 ? 8 : (uint32_t)left;
        raster_pass(&g, step);
        left -= step;
    }
    uint32_t level = raster_level(&g), root = 0;
    int64_t corner = -((int64_t)1 << (level - 1));
    for (int attempt = 0; attempt < 2 && !root; ++attempt) {
        root = store_rec(coordinator(), &g, level, corner, corner);
        if (hl_memory_failed()) {
            root = 0;
            hl_gc(coordinator());
            ATOMIC_STORE(&e->abort_jobs, 0u);
        }
    }
    if (!root) { e->raster_root = 0; coord_leave(); return GOL_ERROR_MEMORY; }
    u->root = root;
    u->level = level;
    u->generation += (uint64_t)1 << k;
    e->raster_root = root;
    e->raster_level = level;
    coord_leave();
    return GOL_OK;
}
