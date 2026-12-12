// Hashlife core (plan 6.1): hash-consed quadtree in a shared arena, the SIMD
// base case, variable step size 2^k, GC with weak result caches, and the
// universe helpers (expand, shrink, edit, bounds).
#include "engine.h"

// ---- Allocation -----------------------------------------------------------
//
// Workers take slots in chunks from the global pool (a never-used bump range,
// or free chunks rebuilt by the GC), so allocation has no contention. A free
// slot links to the next free slot of its chunk through child[0]; the head
// of a chunk links to the next chunk through child[1].

static bool take_chunk(Worker *w) {
    Engine *e = engine();
    // Free chunks: pop-only while jobs run, so a plain CAS has no ABA problem.
    uint32_t head = ATOMIC_LOAD(&e->free_chunks);
    while (head) {
        uint32_t next = ATOMIC_LOAD_RELAXED(&node_at(head)->child[1]);
        if (ATOMIC_CAS(&e->free_chunks, &head, next)) {
            w->alloc_free = head;
            uint32_t count = 0;
            for (uint32_t i = head; i; i = node_at(i)->child[0]) ++count;
            w->alloc_free_count = count;
            ATOMIC_ADD(&e->in_use, count);
            return true;
        }
    }
    uint32_t start = ATOMIC_ADD(&e->bump, ALLOC_CHUNK);
    if (start >= e->capacity) return false;
    uint32_t end = start + ALLOC_CHUNK;
    if (end > e->capacity) end = e->capacity;
    w->alloc_next = start;
    w->alloc_end = end;
    ATOMIC_ADD(&e->in_use, end - start);
    return true;
}

bool hl_memory_failed(void) { return ATOMIC_LOAD(&engine()->abort_jobs) != 0; }

uint32_t hl_alloc(Worker *w) {
    for (;;) {
        if (w->alloc_free) {
            uint32_t i = w->alloc_free;
            w->alloc_free = node_at(i)->child[0];
            --w->alloc_free_count;
            return i;
        }
        if (w->alloc_next < w->alloc_end) return w->alloc_next++;
        if (!take_chunk(w)) {
            // Out of memory: every task drains quickly and the job fails with
            // GOL_ERROR_MEMORY; the coordinator collects and retries.
            ATOMIC_OR(&engine()->abort_jobs, 1u);
            return 0;
        }
    }
}

void hl_free_slot(Worker *w, uint32_t i) {
    node_at(i)->child[0] = w->alloc_free;
    w->alloc_free = i;
    ++w->alloc_free_count;
}

GOL_INLINE void set_kind(uint32_t i, bool leaf) {
    uint32_t bit = 1u << (i & 31);
    if (leaf) ATOMIC_OR(&kind_bits()[i >> 5], bit);
    else __atomic_fetch_and(&kind_bits()[i >> 5], ~bit, __ATOMIC_SEQ_CST);
}

// ---- Hashing --------------------------------------------------------------

GOL_INLINE uint32_t mix64(uint64_t h) {
    h ^= h >> 33; h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return (uint32_t)h;
}
GOL_INLINE uint32_t hash_node(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    uint64_t x = ((uint64_t)a << 32 | b) * 0x9e3779b97f4a7c15ull;
    uint64_t y = ((uint64_t)c << 32 | d) * 0xc2b2ae3d27d4eb4full;
    return mix64(x ^ (y << 1 | y >> 63));
}
GOL_INLINE uint32_t hash_leaf(const uint16_t rows[16]) {
    const uint64_t *q = (const uint64_t *)rows;
    uint64_t h = 0x243f6a8885a308d3ull;
    for (int i = 0; i < 4; ++i) h = (h ^ q[i]) * 0x9e3779b97f4a7c15ull + (h >> 29);
    return mix64(h);
}

GOL_INLINE uint64_t sat_add(uint64_t a, uint64_t b) { uint64_t s = a + b; return s > POP_MASK ? POP_MASK : s; }

uint32_t hl_leaf_population(uint32_t i) {
    const uint64_t *q = (const uint64_t *)leaf_at(i)->row;
    return (uint32_t)(__builtin_popcountll(q[0]) + __builtin_popcountll(q[1]) +
        __builtin_popcountll(q[2]) + __builtin_popcountll(q[3]));
}

uint64_t hl_population(uint32_t i, uint32_t level) {
    if (level == LEAF_LEVEL) return hl_leaf_population(i);
    return node_at(i)->pop_level & POP_MASK;
}

uint32_t hl_leaf(Worker *w, const uint16_t rows[16]) {
    Engine *e = engine();
    uint32_t *t = table();
    uint32_t mask = e->table_mask, h = hash_leaf(rows) & mask, fresh = 0;
    for (;;) {
        uint32_t s = ATOMIC_LOAD(&t[h]);
        if (!s) {
            if (!fresh) {
                fresh = hl_alloc(w);
                if (!fresh) return e->empty[LEAF_LEVEL];
                gol_memcpy(leaf_at(fresh)->row, rows, 32);
                set_kind(fresh, true);
                ++w->stats.nodes_created;
            }
            uint32_t expected = 0;
            if (ATOMIC_CAS(&t[h], &expected, fresh)) return fresh;
            s = expected;
        }
        if (is_leaf(s) && !__builtin_memcmp(leaf_at(s)->row, rows, 32)) {
            if (fresh) hl_free_slot(w, fresh);
            return s;
        }
        h = (h + 1) & mask;
    }
}

uint32_t hl_node(Worker *w, uint32_t nw, uint32_t ne, uint32_t sw, uint32_t se, uint32_t level) {
    Engine *e = engine();
    uint32_t *t = table();
    uint32_t mask = e->table_mask, h = hash_node(nw, ne, sw, se) & mask, fresh = 0;
    for (;;) {
        uint32_t s = ATOMIC_LOAD(&t[h]);
        if (!s) {
            if (!fresh) {
                fresh = hl_alloc(w);
                if (!fresh) return e->empty[level];
                Node *n = node_at(fresh);
                n->child[0] = nw; n->child[1] = ne; n->child[2] = sw; n->child[3] = se;
                n->result = 0;
                uint32_t sub = level - 1;
                uint64_t pop = sat_add(sat_add(hl_population(nw, sub), hl_population(ne, sub)),
                    sat_add(hl_population(sw, sub), hl_population(se, sub)));
                n->pop_level = pop | ((uint64_t)level << 56);
                set_kind(fresh, false);
                ++w->stats.nodes_created;
            }
            uint32_t expected = 0;
            if (ATOMIC_CAS(&t[h], &expected, fresh)) return fresh;
            s = expected;
        }
        if (!is_leaf(s)) {
            const Node *n = node_at(s);
            if (n->child[0] == nw && n->child[1] == ne && n->child[2] == sw && n->child[3] == se) {
                if (fresh) hl_free_slot(w, fresh);
                return s;
            }
        }
        h = (h + 1) & mask;
    }
}

uint32_t hl_empty(uint32_t level) { return engine()->empty[level]; }

void hl_init_empties(Worker *w) {
    Engine *e = engine();
    uint16_t zero[16] = {0};
    e->empty[LEAF_LEVEL] = hl_leaf(w, zero);
    for (uint32_t l = LEAF_LEVEL + 1; l <= MAX_LEVEL + 1; ++l) {
        uint32_t c = e->empty[l - 1];
        e->empty[l] = hl_node(w, c, c, c, c, l);
    }
}

// ---- Result cache (plan 6.1: variable step size) --------------------------
//
// The tag in the high word says which computation a cached result belongs
// to: the rule epoch, plus 0xff for the maximal step 2^(level-2) or k for a
// partial step 2^k. Changing k needs no flush at all, and switching back to
// an earlier k finds its results still cached. Only levels with
// level - 2 > k depend on k; below that the result is always the maximal step.

GOL_INLINE uint32_t result_tag(uint32_t level, uint32_t k) {
    uint32_t step = k >= level - 2 ? 0xffu : k;
    return (engine()->rule_epoch << 8) | step;
}

uint32_t hl_cached_result(uint32_t i, uint32_t level, uint32_t k) {
    uint64_t word = ATOMIC_LOAD(&node_at(i)->result);
    return (uint32_t)(word >> 32) == result_tag(level, k) ? (uint32_t)word : 0;
}

void hl_store_result(uint32_t i, uint32_t level, uint32_t k, uint32_t result) {
    // A result computed after an allocation failure may be wrong; never cache it.
    if (!result || hl_memory_failed()) return;
    ATOMIC_STORE(&node_at(i)->result, (uint64_t)result_tag(level, k) << 32 | result);
}

void hl_set_rule(const Rule *rule) {
    Engine *e = engine();
    e->rule = *rule;
    kernel_rule_init(&e->kernel_rule, rule);
    if (++e->rule_epoch >= (1u << 24)) {
        // Wrapped: clear every cached result so old tags cannot match.
        e->rule_epoch = 1;
        for (uint32_t i = 1; i < e->bump && i < e->capacity; ++i)
            if (!is_leaf(i)) node_at(i)->result = 0;
    }
}

// ---- Base case and recursion ----------------------------------------------

uint32_t hl_base_case(Worker *w, uint32_t node, uint32_t k) {
    uint32_t cached = hl_cached_result(node, 5, k);
    if (cached) return cached;
    const Node *n = node_at(node);
    if (!(n->pop_level & POP_MASK)) return engine()->empty[LEAF_LEVEL];
    uint32_t rows[32] __attribute__((aligned(16)));
    kernel_assemble(leaf_at(n->child[0])->row, leaf_at(n->child[1])->row,
        leaf_at(n->child[2])->row, leaf_at(n->child[3])->row, rows);
    uint16_t out[16] __attribute__((aligned(16)));
    unsigned gens = 1u << (k < 3 ? k : 3);
    kernel_step32(rows, out, gens, &engine()->kernel_rule);
    ++w->stats.kernel_calls;
    uint32_t r = hl_leaf(w, out);
    hl_store_result(node, 5, k, r);
    return r;
}

// Centre of a 2x2 arrangement of level-`level` nodes: a level-`level` node.
static uint32_t centre4(Worker *w, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t level) {
    if (level == LEAF_LEVEL) {
        uint32_t rows[32];
        kernel_assemble(leaf_at(a)->row, leaf_at(b)->row, leaf_at(c)->row, leaf_at(d)->row, rows);
        uint16_t out[16];
        for (int r = 0; r < 16; ++r) out[r] = (uint16_t)(rows[8 + r] >> 8);
        return hl_leaf(w, out);
    }
    return hl_node(w, node_at(a)->child[3], node_at(b)->child[2], node_at(c)->child[1], node_at(d)->child[0], level);
}

// Centre of one node: the level-1 node made of its four inner grandchildren.
uint32_t hl_centre(Worker *w, uint32_t node, uint32_t level) {
    const Node *n = node_at(node);
    return centre4(w, n->child[0], n->child[1], n->child[2], n->child[3], level - 1);
}

static void grandchildren(uint32_t node, uint32_t g[4][4]) {
    const Node *n = node_at(node);
    for (int q = 0; q < 4; ++q) {
        const Node *c = node_at(n->child[q]);
        int r0 = (q >> 1) * 2, c0 = (q & 1) * 2;
        g[r0][c0] = c->child[0]; g[r0][c0 + 1] = c->child[1];
        g[r0 + 1][c0] = c->child[2]; g[r0 + 1][c0 + 1] = c->child[3];
    }
}

// Phase 0: the nine overlapping level-1 subnodes (maximal step; their
// results are still needed) or their centres (partial step; no computation).
void hl_nine(Worker *w, uint32_t node, uint32_t level, uint32_t k, uint32_t out[9], bool *need_compute) {
    uint32_t g[4][4];
    grandchildren(node, g);
    bool full = k >= level - 2;
    *need_compute = full;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            out[i * 3 + j] = full
                ? hl_node(w, g[i][j], g[i][j + 1], g[i + 1][j], g[i + 1][j + 1], level - 1)
                : centre4(w, g[i][j], g[i][j + 1], g[i + 1][j], g[i + 1][j + 1], level - 2);
}

// Phase 1: four level-1 nodes from the 3x3 grid of level-2 results.
uint32_t hl_four(Worker *w, const uint32_t r[9], uint32_t level, uint32_t out[4]) {
    for (int i = 0; i < 2; ++i)
        for (int j = 0; j < 2; ++j)
            out[i * 2 + j] = hl_node(w, r[i * 3 + j], r[i * 3 + j + 1], r[(i + 1) * 3 + j], r[(i + 1) * 3 + j + 1], level - 1);
    return 4;
}

uint32_t hl_join(Worker *w, const uint32_t r[4], uint32_t level) {
    return hl_node(w, r[0], r[1], r[2], r[3], level - 1);
}

// Serial recursion, used below the parallel cutoff level and by the
// single-worker fallback. Returns the centre (level - 1) of `node` after
// 2^min(k, level-2) generations.
uint32_t hl_result_serial(Worker *w, uint32_t node, uint32_t level, uint32_t k) {
    if (level == 5) return hl_base_case(w, node, k);
    uint32_t cached = hl_cached_result(node, level, k);
    if (cached) return cached;
    Engine *e = engine();
    if (!(node_at(node)->pop_level & POP_MASK)) return e->empty[level - 1];
    if (hl_memory_failed()) return e->empty[level - 1];
    ++w->stats.serial_nodes;
    uint32_t nine[9], four[4];
    bool compute;
    hl_nine(w, node, level, k, nine, &compute);
    if (compute) for (int i = 0; i < 9; ++i) nine[i] = hl_result_serial(w, nine[i], level - 1, k);
    hl_four(w, nine, level, four);
    for (int i = 0; i < 4; ++i) four[i] = hl_result_serial(w, four[i], level - 1, k);
    uint32_t r = hl_join(w, four, level);
    hl_store_result(node, level, k, r);
    return r;
}

// ---- Universe helpers -------------------------------------------------------

uint32_t hl_expand(Worker *w, uint32_t root, uint32_t level) {
    const Node *n = node_at(root);
    uint32_t E = engine()->empty[level - 1];
    uint32_t nw = hl_node(w, E, E, E, n->child[0], level);
    uint32_t ne = hl_node(w, E, E, n->child[1], E, level);
    uint32_t sw = hl_node(w, E, n->child[2], E, E, level);
    uint32_t se = hl_node(w, n->child[3], E, E, E, level);
    return hl_node(w, nw, ne, sw, se, level + 1);
}

// True when everything alive lies in the centre quarter (the four inner
// grandchildren); level must be at least 6.
bool hl_centred(uint32_t root, uint32_t level) {
    uint32_t g[4][4];
    grandchildren(root, g);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            bool inner = (i == 1 || i == 2) && (j == 1 || j == 2);
            if (!inner && hl_population(g[i][j], level - 2)) return false;
        }
    return true;
}

void hl_shrink(Worker *w, Universe *u) {
    while (u->level > 6 && hl_centred(u->root, u->level)) {
        u->root = hl_centre(w, u->root, u->level);
        --u->level;
    }
}

static uint64_t half_extent(uint32_t level) { return (uint64_t)1 << (level - 1); }

int hl_get_cell(uint32_t root, uint32_t level, int64_t x, int64_t y) {
    uint64_t h = half_extent(level);
    if (x < -(int64_t)h || x >= (int64_t)h || y < -(int64_t)h || y >= (int64_t)h) return 0;
    uint64_t ux = (uint64_t)x + h, uy = (uint64_t)y + h;
    uint32_t i = root;
    for (uint32_t l = level; l > LEAF_LEVEL; --l) {
        if (!(node_at(i)->pop_level & POP_MASK)) return 0;
        uint32_t q = (uint32_t)(((uy >> (l - 1)) & 1) * 2 + ((ux >> (l - 1)) & 1));
        i = node_at(i)->child[q];
    }
    return (leaf_at(i)->row[uy & 15] >> (ux & 15)) & 1;
}

static uint32_t set_rec(Worker *w, uint32_t i, uint32_t l, uint64_t ux, uint64_t uy, int value) {
    if (l == LEAF_LEVEL) {
        uint16_t rows[16];
        gol_memcpy(rows, leaf_at(i)->row, 32);
        uint16_t bit = (uint16_t)(1u << (ux & 15));
        if (value) rows[uy & 15] |= bit; else rows[uy & 15] &= (uint16_t)~bit;
        return hl_leaf(w, rows);
    }
    const Node *n = node_at(i);
    uint32_t c[4] = {n->child[0], n->child[1], n->child[2], n->child[3]};
    uint32_t q = (uint32_t)(((uy >> (l - 1)) & 1) * 2 + ((ux >> (l - 1)) & 1));
    c[q] = set_rec(w, c[q], l - 1, ux, uy, value);
    return hl_node(w, c[0], c[1], c[2], c[3], l);
}

// Path copy: O(level). The coordinate must lie inside the root.
uint32_t hl_set_cell(Worker *w, uint32_t root, uint32_t level, int64_t x, int64_t y, int value) {
    uint64_t h = half_extent(level);
    return set_rec(w, root, level, (uint64_t)x + h, (uint64_t)y + h, value);
}

// Grows the universe until [x0, x1] x [y0, y1] lies inside the root.
int hl_universe_fit(Worker *w, Universe *u, int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    for (;;) {
        int64_t h = (int64_t)half_extent(u->level);
        if (x0 >= -h && x1 < h && y0 >= -h && y1 < h) return GOL_OK;
        if (u->level >= MAX_LEVEL - 1) return GOL_ERROR_TOO_LARGE;
        u->root = hl_expand(w, u->root, u->level);
        ++u->level;
    }
}

uint32_t hl_or(Worker *w, uint32_t a, uint32_t b, uint32_t level) {
    if (a == b) return a;
    if (!hl_population(a, level)) return b;
    if (!hl_population(b, level)) return a;
    if (level == LEAF_LEVEL) {
        uint16_t rows[16];
        for (int r = 0; r < 16; ++r) rows[r] = leaf_at(a)->row[r] | leaf_at(b)->row[r];
        return hl_leaf(w, rows);
    }
    const Node *na = node_at(a), *nb = node_at(b);
    uint32_t c[4];
    for (int q = 0; q < 4; ++q) c[q] = hl_or(w, na->child[q], nb->child[q], level - 1);
    return hl_node(w, c[0], c[1], c[2], c[3], level);
}

// ---- Bounding box -------------------------------------------------------------
//
// Four directional searches; each only descends into the children that can
// contain the extreme row or column. Coordinates are relative to the node's
// north-west corner.

static uint64_t leaf_extreme(uint32_t i, int side) {
    const uint16_t *row = leaf_at(i)->row;
    if (side == 0) { for (int r = 0; r < 16; ++r) if (row[r]) return (uint64_t)r; }
    else if (side == 1) { for (int r = 15; r >= 0; --r) if (row[r]) return (uint64_t)r; }
    else {
        uint16_t all = 0;
        for (int r = 0; r < 16; ++r) all |= row[r];
        return side == 2 ? (uint64_t)__builtin_ctz(all) : (uint64_t)(31 - __builtin_clz(all));
    }
    return 0;
}

// side: 0 min y, 1 max y, 2 min x, 3 max x. The node must be non-empty.
static uint64_t extreme(uint32_t i, uint32_t level, int side) {
    if (level == LEAF_LEVEL) return leaf_extreme(i, side);
    const Node *n = node_at(i);
    uint64_t half = (uint64_t)1 << (level - 1);
    // First pair is preferred (contains the extreme if non-empty).
    static const uint8_t pairs[4][4] = {{0, 1, 2, 3}, {2, 3, 0, 1}, {0, 2, 1, 3}, {1, 3, 0, 2}};
    const uint8_t *p = pairs[side];
    bool vertical = side < 2;
    for (int pass = 0; pass < 2; ++pass) {
        uint32_t a = n->child[p[pass * 2]], b = n->child[p[pass * 2 + 1]];
        bool ha = hl_population(a, level - 1) != 0, hb = hl_population(b, level - 1) != 0;
        if (!ha && !hb) continue;
        uint8_t qa = p[pass * 2], qb = p[pass * 2 + 1];
        uint64_t best = 0; bool have = false;
        uint32_t qs[2] = {qa, qb}; bool hs[2] = {ha, hb}; uint32_t cs[2] = {a, b};
        for (int s = 0; s < 2; ++s) {
            if (!hs[s]) continue;
            uint64_t off = vertical ? ((qs[s] >> 1) ? half : 0) : ((qs[s] & 1) ? half : 0);
            uint64_t v = off + extreme(cs[s], level - 1, side);
            if (!have || ((side & 1) ? v > best : v < best)) best = v;
            have = true;
        }
        return best;
    }
    return 0;
}

bool hl_bounds(uint32_t root, uint32_t level, int64_t *x0, int64_t *y0, int64_t *x1, int64_t *y1) {
    if (!hl_population(root, level)) return false;
    int64_t h = (int64_t)half_extent(level);
    *y0 = (int64_t)extreme(root, level, 0) - h;
    *y1 = (int64_t)extreme(root, level, 1) - h;
    *x0 = (int64_t)extreme(root, level, 2) - h;
    *x1 = (int64_t)extreme(root, level, 3) - h;
    return true;
}

static uint32_t node_level_or_leaf(uint32_t i) { return is_leaf(i) ? LEAF_LEVEL : node_level(i); }

// ---- Roots ----------------------------------------------------------------------

uint32_t root_acquire_level(uint32_t node, uint32_t level) {
    Engine *e = engine();
    for (uint32_t i = 1; i < ROOT_SLOTS; ++i)
        if (!e->root_count[i]) { e->root_node[i] = node; e->root_level[i] = level; e->root_count[i] = 1; return i; }
    return 0;
}

uint32_t root_acquire(uint32_t node) { return root_acquire_level(node, node_level_or_leaf(node)); }

void root_release(uint32_t handle) {
    Engine *e = engine();
    if (handle && handle < ROOT_SLOTS && e->root_count[handle]) {
        if (!--e->root_count[handle]) e->root_node[handle] = 0;
    }
}

// ---- Garbage collection (plan 6.1) -------------------------------------------------
//
// Runs at a safe point: no task is in flight. Roots are the universe, the
// root registry (history, undo, clipboard, megacell templates, the renderer's
// root), the empty nodes and every live frame. Cached results are weak:
// marking does not follow them, and a survivor whose result was freed has
// its result cleared. Then the hash table is rebuilt and the free slots are
// linked into chunks.

GOL_INLINE bool marked(uint32_t i) { return (mark_bits()[i >> 5] >> (i & 31)) & 1; }
GOL_INLINE void set_mark(uint32_t i) { mark_bits()[i >> 5] |= 1u << (i & 31); }

static void mark(uint32_t i, uint32_t level) {
    while (i && !marked(i)) {
        set_mark(i);
        if (level == LEAF_LEVEL) return;
        const Node *n = node_at(i);
        mark(n->child[0], level - 1);
        mark(n->child[1], level - 1);
        mark(n->child[2], level - 1);
        // Tail call for the last child.
        i = n->child[3];
        --level;
    }
}

void gc_mark(uint32_t i, uint32_t level) { mark(i, level); }



static void rehash(uint32_t i) {
    Engine *e = engine();
    uint32_t *t = table();
    uint32_t h;
    if (is_leaf(i)) h = hash_leaf(leaf_at(i)->row);
    else { const Node *n = node_at(i); h = hash_node(n->child[0], n->child[1], n->child[2], n->child[3]); }
    h &= e->table_mask;
    while (t[h]) h = (h + 1) & e->table_mask;
    t[h] = i;
}

bool hl_gc_wanted(void) {
    Engine *e = engine();
    return ATOMIC_LOAD_RELAXED(&e->in_use) >= e->gc_threshold;
}

int hl_gc(Worker *w) {
    (void)w;
    Engine *e = engine();
    uint32_t limit = e->bump < e->capacity ? e->bump : e->capacity;
    gol_memset(mark_bits(), 0, e->capacity / 8);
    for (uint32_t l = LEAF_LEVEL; l <= MAX_LEVEL + 1; ++l) mark(e->empty[l], l);
    mark(e->universe.root, e->universe.level);
    for (uint32_t i = 1; i < ROOT_SLOTS; ++i)
        if (e->root_count[i] && e->root_node[i]) mark(e->root_node[i], node_level_or_leaf(e->root_node[i]));
    sched_mark_frames();
    sched_mark_jobs();
    // The raster's last synchronised root may be freed and its slot reused.
    if (e->raster_root && !marked(e->raster_root)) e->raster_root = 0;

    gol_memset(table(), 0, ((uint64_t)e->table_mask + 1) * 4);
    uint32_t live = 0, chunk_head = 0, chunk_tail = 0, chunk_size = 0, chunks = 0;
    for (uint32_t i = 1; i < limit; ++i) {
        if (marked(i)) {
            ++live;
            if (!is_leaf(i)) {
                Node *n = node_at(i);
                uint32_t r = (uint32_t)n->result;
                if (r && !marked(r)) n->result = 0;
            }
            rehash(i);
        } else {
            // Free: link into the current chunk.
            kind_bits()[i >> 5] &= ~(1u << (i & 31));
            Node *n = node_at(i);
            n->child[0] = 0;
            if (!chunk_head) { chunk_head = i; n->child[1] = 0; chunk_size = 0; }
            else node_at(chunk_tail)->child[0] = i;
            chunk_tail = i;
            if (++chunk_size == ALLOC_CHUNK) {
                node_at(chunk_head)->child[1] = chunks;
                chunks = chunk_head;
                chunk_head = 0;
            }
        }
    }
    if (chunk_head) { node_at(chunk_head)->child[1] = chunks; chunks = chunk_head; }
    e->free_chunks = chunks;
    for (uint32_t i = 0; i <= e->worker_count; ++i) {
        Worker *x = &e->workers[i];
        x->alloc_free = 0; x->alloc_free_count = 0; x->alloc_next = x->alloc_end = 0;
    }
    e->in_use = live;
    e->last_gc_live = live;
    ++e->gc_count;
    // If the survivors alone fill most of the arena, collecting again soon
    // would make no progress: report memory pressure instead.
    return live >= e->capacity - e->capacity / 8 ? GOL_ERROR_MEMORY : GOL_OK;
}
