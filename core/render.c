// Viewport extraction (plan 6.4): the visible part of the universe becomes a
// grid of 8-bit samples, each covering 2^z x 2^z cells. At z = 0 a sample is
// one cell (0 or 255); above that it is the density, taken from the cached
// node populations, so the cost scales with the pixels, not the cells.
// Extraction runs as a flat job: one task per 64x64-sample tile.
#include "engine.h"

#define TILE 64

typedef struct Extract {
    uint32_t z, width, height;
    uint8_t *out;
    int64_t ox, oy;             // viewport origin in samples
    int64_t tx0, ty0, tx1, ty1; // this tile, in samples
} Extract;

GOL_INLINE uint8_t density(uint64_t pop, uint32_t z) {
    if (!pop) return 0;
    uint32_t shift = 2 * z - 8;  // pop * 256 / 4^z, for z >= 4
    uint64_t d = shift >= 64 ? 0 : pop >> shift;
    if (d > 255) d = 255;
    return d ? (uint8_t)d : 1;
}

GOL_INLINE void put(const Extract *x, int64_t sx, int64_t sy, uint8_t value) {
    uint8_t *p = &x->out[(uint64_t)(sy - x->oy) * x->width + (uint64_t)(sx - x->ox)];
    uint32_t sum = (uint32_t)*p + value;
    *p = sum > 255 ? 255 : (uint8_t)sum;
}

static void leaf_samples(const Extract *x, uint32_t leaf, int64_t sx, int64_t sy) {
    const uint16_t *row = leaf_at(leaf)->row;
    uint32_t b = 1u << x->z, per = 16u >> x->z;
    for (uint32_t j = 0; j < per; ++j) {
        int64_t y = sy + j;
        if (y < x->ty0 || y >= x->ty1) continue;
        for (uint32_t i = 0; i < per; ++i) {
            int64_t xx = sx + i;
            if (xx < x->tx0 || xx >= x->tx1) continue;
            uint32_t count = 0;
            uint16_t mask = (uint16_t)(((1u << b) - 1) << (i * b));
            for (uint32_t r = 0; r < b; ++r) count += (uint32_t)__builtin_popcount(row[j * b + r] & mask);
            if (count) put(x, xx, y, (uint8_t)(count * 255u / (b * b)) | 1u);
        }
    }
}

// The node covers samples [sx, sx + 2^(level - z)) in both axes.
static void visit(const Extract *x, uint32_t node, uint32_t level, int64_t sx, int64_t sy) {
    uint64_t pop = hl_population(node, level);
    if (!pop) return;
    uint64_t size = (uint64_t)1 << (level - x->z);  // level >= z throughout
    if ((int64_t)((uint64_t)sx + size) <= x->tx0 || sx >= x->tx1 ||
        (int64_t)((uint64_t)sy + size) <= x->ty0 || sy >= x->ty1) return;
    if (level == x->z) { put(x, sx, sy, density(pop, x->z)); return; }
    if (level == LEAF_LEVEL) { leaf_samples(x, node, sx, sy); return; }
    const Node *n = node_at(node);
    int64_t half = (int64_t)(size >> 1);
    visit(x, n->child[0], level - 1, sx, sy);
    visit(x, n->child[1], level - 1, sx + half, sy);
    visit(x, n->child[2], level - 1, sx, sy + half);
    visit(x, n->child[3], level - 1, sx + half, sy + half);
}

static void run_tile(Job *j, uint32_t tile) {
    Extract x;
    uint32_t root = j->args[0], level = j->args[1];
    x.z = j->args[2]; x.width = j->args[3]; x.height = j->args[4];
    x.out = mem_at(j->args[5]);
    x.ox = (int64_t)((uint64_t)j->args[7] << 32 | j->args[6]);
    x.oy = (int64_t)((uint64_t)j->args[9] << 32 | j->args[8]);
    uint32_t across = (x.width + TILE - 1) / TILE;
    uint32_t tx = tile % across, ty = tile / across;
    x.tx0 = x.ox + (int64_t)tx * TILE; x.ty0 = x.oy + (int64_t)ty * TILE;
    x.tx1 = x.tx0 + TILE; x.ty1 = x.ty0 + TILE;
    if (x.tx1 > x.ox + (int64_t)x.width) x.tx1 = x.ox + x.width;
    if (x.ty1 > x.oy + (int64_t)x.height) x.ty1 = x.oy + x.height;
    for (int64_t y = x.ty0; y < x.ty1; ++y)
        gol_memset(&x.out[(uint64_t)(y - x.oy) * x.width + (uint64_t)(x.tx0 - x.ox)], 0, (size_t)(x.tx1 - x.tx0));
    // The root's north-west corner, in samples (level >= z + 2, so exact).
    int64_t corner = -(int64_t)((uint64_t)1 << (level - 1 - x.z));
    visit(&x, root, level, corner, corner);
}

void extract_task(Worker *w, uint32_t job, uint32_t tile) {
    run_tile(&engine()->jobs[job], tile);
    sched_complete_flat_task(w, job);
}

// Samples at zoom z need the root at level z + 2 or more (then every node
// at level >= z lies on the sample grid). Expands virtually if necessary.
uint32_t extract_prepare_root(uint32_t root, uint32_t level, uint32_t z, uint32_t *out_level) {
    Worker *c = coordinator();
    while (level < z + 2 || level < 6) { root = hl_expand(c, root, level); ++level; }
    *out_level = level;
    return root;
}

uint32_t extract_submit(uint32_t root, uint32_t level, uint32_t z, int64_t sx0, int64_t sy0,
                        uint32_t width, uint32_t height, uint32_t out_offset) {
    uint32_t args[10] = {root, level, z, width, height, out_offset,
        (uint32_t)(uint64_t)sx0, (uint32_t)((uint64_t)sx0 >> 32),
        (uint32_t)(uint64_t)sy0, (uint32_t)((uint64_t)sy0 >> 32)};
    uint32_t tiles = ((width + TILE - 1) / TILE) * ((height + TILE - 1) / TILE);
    return sched_submit_flat(JOB_EXTRACT, tiles, args, 10);
}
