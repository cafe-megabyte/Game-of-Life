// Pattern files (plan 6.1): read RLE, Macrocell (.mc), Life 1.05, Life 1.06
// and plaintext .cells; write RLE, .mc, Life 1.06 and .cells.
//
// Reading is a streaming state machine: JS feeds the file in chunks through
// the transfer buffer. Cells go into a builder (a hash map of 16x16 leaves in
// the scratch region); when the map fills it is sorted in Morton order,
// turned into a quadtree bottom-up and OR-ed into the accumulated pattern.
// Macrocell builds nodes directly, with a line table in the scratch region.
//
// Writing streams through the transfer buffer and the host's `host_write`
// callback (a WASM import; a function pointer in native builds).
#include "engine.h"


#define LINE_MAX 4096
#define COMMENT_MAX 16384
#define COORD_LIMIT ((int64_t)1 << 40)  // cell coordinates of list formats

typedef struct BuildEntry {
    int32_t lx, ly;       // leaf coordinates (cells / 16, floor)
    uint64_t key;         // Morton key, computed at flush
    uint16_t rows[16];
} BuildEntry;

typedef struct Loader {
    uint32_t active, format, status;
    int64_t offset_x, offset_y;  // added to every cell (paste position)
    uint32_t rule_seen;
    Rule rule;
    uint64_t generation;
    // Builder.
    uint32_t root_handle;       // accumulated pattern (a GC root)
    uint32_t root_level;
    uint32_t root;
    uint64_t map_capacity, map_count;
    // Text state.
    uint32_t line_length;
    char line[LINE_MAX];
    uint32_t in_body;           // header done
    int64_t x, y, x0;           // cursor (RLE, cells, 1.05)
    uint64_t count;             // RLE run count being read
    uint32_t done;
    // Macrocell.
    uint64_t mc_lines;
    uint32_t mc_root, mc_root_level;
    // Comments, returned to JS.
    uint32_t comment_length;
    char comment[COMMENT_MAX];
} Loader;

// The loader state lives at the start of the scratch region; the builder map
// or Macrocell line table follows it.
// The scratch region has two halves: the loader (and its builder map or
// Macrocell line table) in the first, the readers and writers (row bands,
// Macrocell dedupe maps) in the second, so a tree can be read while another
// is being built (paste, rotate, mirror).
GOL_INLINE uint64_t scratch_half(void) { return (engine()->scratch_bytes / 2) & ~(uint64_t)63; }
GOL_INLINE Loader *loader(void) { return (Loader *)scratch(); }
GOL_INLINE uint8_t *scratch_after_loader(void) { return scratch() + GOL_ALIGN_UP(sizeof(Loader), 64); }
GOL_INLINE uint64_t scratch_free_bytes(void) { return scratch_half() - GOL_ALIGN_UP(sizeof(Loader), 64); }
GOL_INLINE uint8_t *reader_area(void) { return scratch() + scratch_half(); }
GOL_INLINE uint64_t reader_bytes(void) { return engine()->scratch_bytes - scratch_half(); }
GOL_INLINE BuildEntry *map(void) { return (BuildEntry *)scratch_after_loader(); }

// ---- Builder -----------------------------------------------------------------------

static uint64_t spread(uint64_t v) {  // 28 bits -> even bit positions
    v &= 0xfffffffull;
    v = (v | v << 16) & 0x0000ffff0000ffffull;
    v = (v | v << 8) & 0x00ff00ff00ff00ffull;
    v = (v | v << 4) & 0x0f0f0f0f0f0f0f0full;
    v = (v | v << 2) & 0x3333333333333333ull;
    v = (v | v << 1) & 0x5555555555555555ull;
    return v;
}

static void builder_reset_map(void) {
    Loader *l = loader();
    uint64_t bytes = scratch_free_bytes();
    uint64_t cap = 1;
    while (cap * 2 * sizeof(BuildEntry) <= bytes) cap *= 2;
    l->map_capacity = cap;
    l->map_count = 0;
    BuildEntry *m = map();
    for (uint64_t i = 0; i < cap; ++i) { m[i].lx = INT32_MIN; }
}

static void sift(BuildEntry *a, uint64_t start, uint64_t end) {
    uint64_t root = start;
    while (2 * root + 1 < end) {
        uint64_t child = 2 * root + 1, swap = root;
        if (a[swap].key < a[child].key) swap = child;
        if (child + 1 < end && a[swap].key < a[child + 1].key) swap = child + 1;
        if (swap == root) return;
        BuildEntry t = a[root]; a[root] = a[swap]; a[swap] = t;
        root = swap;
    }
}

static void heap_sort(BuildEntry *a, uint64_t n) {
    if (n < 2) return;
    for (uint64_t start = n / 2; start-- > 0;) sift(a, start, n);
    for (uint64_t end = n - 1; end > 0; --end) {
        BuildEntry t = a[0]; a[0] = a[end]; a[end] = t;
        sift(a, 0, end);
    }
}

// Builds the subtree for entries [lo, hi) (sorted) at `level`; `shift` is the
// Morton bit position of this level's quadrant.
static uint32_t build(Worker *w, const BuildEntry *a, uint64_t lo, uint64_t hi, uint32_t level) {
    if (lo == hi) return hl_empty(level);
    if (level == LEAF_LEVEL) return hl_leaf(w, a[lo].rows);
    uint32_t shift = 2 * (level - LEAF_LEVEL - 1);
    uint32_t c[4];
    uint64_t at = lo;
    for (uint32_t q = 0; q < 4; ++q) {
        uint64_t end = at;
        while (end < hi && ((a[end].key >> shift) & 3) == q) ++end;
        c[q] = build(w, a, at, end, level - 1);
        at = end;
    }
    return hl_node(w, c[0], c[1], c[2], c[3], level);
}

static void builder_grow(Worker *w, int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    Loader *l = loader();
    Universe u = {l->root, l->root_level, 0};
    if (hl_universe_fit(w, &u, x0, y0, x1, y1)) { l->status = GOL_ERROR_TOO_LARGE; return; }
    l->root = u.root; l->root_level = u.level;
    engine()->root_node[l->root_handle] = l->root;
}

static int maybe_collect(void) {
    Engine *e = engine();
    if (!hl_gc_wanted()) return GOL_OK;
    for (uint32_t i = 0; i < MAX_JOBS; ++i) if (ATOMIC_LOAD(&e->jobs[i].state) == 2u) return GOL_OK;
    int status = hl_gc(coordinator());
    ATOMIC_STORE(&e->abort_jobs, 0u);
    return status;
}

static void builder_flush(void) {
    Loader *l = loader();
    if (!l->map_count || l->status) return;
    Worker *w = coordinator();
    BuildEntry *m = map();
    uint64_t n = 0;
    int64_t minx = INT64_MAX, miny = INT64_MAX, maxx = INT64_MIN, maxy = INT64_MIN;
    for (uint64_t i = 0; i < l->map_capacity; ++i) {
        if (m[i].lx == INT32_MIN) continue;
        if (n != i) m[n] = m[i];
        if (m[n].lx < minx) minx = m[n].lx;
        if (m[n].lx > maxx) maxx = m[n].lx;
        if (m[n].ly < miny) miny = m[n].ly;
        if (m[n].ly > maxy) maxy = m[n].ly;
        ++n;
    }
    builder_grow(w, minx * 16, miny * 16, maxx * 16 + 15, maxy * 16 + 15);
    if (l->status) return;
    // Leaf coordinates relative to the root's north-west corner.
    int64_t half = (int64_t)1 << (l->root_level - 1 - LEAF_LEVEL);
    for (uint64_t i = 0; i < n; ++i)
        m[i].key = spread((uint64_t)(m[i].ly + half)) << 1 | spread((uint64_t)(m[i].lx + half));
    heap_sort(m, n);
    uint32_t part = build(w, m, 0, n, l->root_level);
    l->root = hl_or(w, l->root, part, l->root_level);
    engine()->root_node[l->root_handle] = l->root;
    if (hl_memory_failed()) { l->status = GOL_ERROR_MEMORY; return; }
    builder_reset_map();
    if (maybe_collect()) l->status = GOL_ERROR_MEMORY;
}

static BuildEntry *builder_entry(int64_t x, int64_t y) {
    Loader *l = loader();
    if (l->status) return 0;
    x += l->offset_x; y += l->offset_y;
    if (x <= -COORD_LIMIT || x >= COORD_LIMIT || y <= -COORD_LIMIT || y >= COORD_LIMIT) { l->status = GOL_ERROR_TOO_LARGE; return 0; }
    if (l->map_count * 2 >= l->map_capacity) { builder_flush(); if (l->status) return 0; }
    int32_t lx = (int32_t)(x >> 4), ly = (int32_t)(y >> 4);
    BuildEntry *m = map();
    uint64_t mask = l->map_capacity - 1;
    uint64_t h = (uint64_t)mix64(((uint64_t)(uint32_t)lx << 32) | (uint32_t)ly) & mask;
    for (;;) {
        BuildEntry *e = &m[h];
        if (e->lx == INT32_MIN) {
            e->lx = lx; e->ly = ly;
            gol_memset(e->rows, 0, sizeof e->rows);
            ++l->map_count;
            return e;
        }
        if (e->lx == lx && e->ly == ly) return e;
        h = (h + 1) & mask;
    }
}

static void builder_set(int64_t x, int64_t y) {
    BuildEntry *e = builder_entry(x, y);
    int64_t ax = x + loader()->offset_x, ay = y + loader()->offset_y;
    if (e) e->rows[ay & 15] |= (uint16_t)(1u << (ax & 15));
}

// A run of live cells in one row: whole leaf rows at a time.
static void builder_run(int64_t x, int64_t y, uint64_t count) {
    int64_t ay = y + loader()->offset_y;
    while (count) {
        int64_t ax = x + loader()->offset_x;
        uint32_t bit = (uint32_t)(ax & 15);
        uint64_t span = 16 - bit;
        if (span > count) span = count;
        BuildEntry *e = builder_entry(x, y);
        if (!e) return;
        e->rows[ay & 15] |= (uint16_t)((((1u << span) - 1) << bit) & 0xffffu);
        x += (int64_t)span;
        count -= span;
    }
}

// ---- Loader entry points ---------------------------------------------------------------

static void comment_append(const char *s, uint32_t n) {
    Loader *l = loader();
    for (uint32_t i = 0; i < n && l->comment_length + 1 < COMMENT_MAX; ++i) l->comment[l->comment_length++] = s[i];
    if (l->comment_length + 1 < COMMENT_MAX) l->comment[l->comment_length++] = '\n';
}

int load_begin(uint32_t format) {
    Engine *e = engine();
    Loader *l = loader();
    if (l->active) root_release(l->root_handle);
    gol_memset(l, 0, offsetof(Loader, comment));
    l->active = 1;
    l->format = format;
    l->rule = rule_life();
    l->root_level = 6;
    l->root = hl_empty(6);
    l->root_handle = root_acquire(l->root);
    if (!l->root_handle) { l->active = 0; return GOL_ERROR_MEMORY; }
    (void)e;
    if (format == FORMAT_MC) {
        l->mc_lines = 0;
    } else builder_reset_map();
    return GOL_OK;
}

static bool starts(const char *s, uint32_t n, const char *prefix) {
    uint32_t i = 0;
    for (; prefix[i]; ++i) if (i >= n || s[i] != prefix[i]) return false;
    return true;
}
static bool fmt_digit(char c) { return c >= '0' && c <= '9'; }
static const char *skip_space(const char *s, const char *end) { while (s < end && (*s == ' ' || *s == '\t')) ++s; return s; }

static bool parse_int(const char **p, const char *end, int64_t *out) {
    const char *s = skip_space(*p, end);
    bool neg = false;
    if (s < end && (*s == '-' || *s == '+')) { neg = *s == '-'; ++s; }
    if (s >= end || !fmt_digit(*s)) return false;
    uint64_t v = 0;
    while (s < end && fmt_digit(*s)) {
        v = v * 10 + (uint64_t)(*s - '0');
        if (v > ((uint64_t)1 << 62)) return false;
        ++s;
    }
    *out = neg ? -(int64_t)v : (int64_t)v;
    *p = s;
    return true;
}

static void set_rule_text(const char *s, uint32_t n) {
    Loader *l = loader();
    Rule r;
    int status = rule_parse(s, n, &r);
    if (status) { engine()->last_rule_error = (uint32_t)status; l->status = GOL_ERROR_RULE; return; }
    l->rule = r;
    l->rule_seen = 1;
}

static uint32_t detect(const char *s, uint32_t n) {
    while (n && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n' || (uint8_t)*s == 0xef || (uint8_t)*s == 0xbb || (uint8_t)*s == 0xbf)) { ++s; --n; }
    if (starts(s, n, "[M2]")) return FORMAT_MC;
    if (starts(s, n, "#Life 1.05")) return FORMAT_LIFE105;
    if (starts(s, n, "#Life 1.06")) return FORMAT_LIFE106;
    if (n && s[0] == '!') return FORMAT_CELLS;
    if (n && (s[0] == '.' || s[0] == 'O' || s[0] == '*')) {
        // Plaintext body without comments, unless it is an RLE body.
        for (uint32_t i = 0; i < n && s[i] != '\n'; ++i) if (s[i] == 'b' || s[i] == '$' || s[i] == 'o') return FORMAT_RLE;
        return FORMAT_CELLS;
    }
    return FORMAT_RLE;
}

// --- RLE ---

static void rle_header(const char *s, uint32_t n) {
    Loader *l = loader();
    // "x = 3, y = 3, rule = B3/S23"
    const char *p = s, *end = s + n;
    while (p < end) {
        p = skip_space(p, end);
        const char *key = p;
        while (p < end && *p != '=' && *p != ',') ++p;
        const char *key_end = p;
        while (key_end > key && (key_end[-1] == ' ' || key_end[-1] == '\t')) --key_end;
        if (p >= end || *p != '=') break;
        ++p;
        const char *value = skip_space(p, end);
        while (p < end && *p != ',') ++p;
        const char *value_end = p;
        if (key_end - key == 4 && key[0] == 'r' && key[1] == 'u' && key[2] == 'l' && key[3] == 'e')
            set_rule_text(value, (uint32_t)(value_end - value));
        if (p < end) ++p;
    }
    (void)l;
}

static void rle_line(const char *s, uint32_t n) {
    Loader *l = loader();
    if (!l->in_body) {
        if (n && s[0] == '#') {
            if (starts(s, n, "#CXRLE")) {
                // Golly's extension: "#CXRLE Pos=-3,-5 Gen=123".
                for (uint32_t i = 6; i + 4 < n; ++i) {
                    if (starts(s + i, n - i, "Pos=")) {
                        const char *p = s + i + 4, *end = s + n; int64_t x, y;
                        if (parse_int(&p, end, &x) && p < end && *p == ',' && (++p, parse_int(&p, end, &y))) { l->x = l->x0 = x; l->y = y; }
                    } else if (starts(s + i, n - i, "Gen=")) {
                        const char *p = s + i + 4; int64_t g;
                        if (parse_int(&p, s + n, &g) && g >= 0) l->generation = (uint64_t)g;
                    }
                }
                return;
            }
            if (n > 1 && (s[1] == 'C' || s[1] == 'c' || s[1] == 'N' || s[1] == 'O'))
                comment_append(s + 2 + (n > 2 && s[2] == ' '), n - 2 - (n > 2 && s[2] == ' '));
            else if (n > 1 && (s[1] == 'P' || s[1] == 'R')) {
                const char *p = s + 2, *end = s + n;
                int64_t x, y;
                if (parse_int(&p, end, &x) && parse_int(&p, end, &y)) { l->x = l->x0 = x; l->y = y; }
            } else if (n > 1 && s[1] == 'r') set_rule_text(s + 2, n - 2);
            return;
        }
        const char *p = skip_space(s, s + n);
        if (p < s + n && *p == 'x') { rle_header(s, n); l->in_body = 1; return; }
        if (p == s + n) return;
        l->in_body = 1;  // body without a header line
    }
    for (uint32_t i = 0; i < n && !l->done && !l->status; ++i) {
        char c = s[i];
        if (fmt_digit(c)) {
            l->count = l->count * 10 + (uint64_t)(c - '0');
            if (l->count > ((uint64_t)1 << 40)) { l->status = GOL_ERROR_TOO_LARGE; return; }
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r') continue;
        uint64_t count = l->count ? l->count : 1;
        l->count = 0;
        if (c == 'b' || c == '.') l->x += (int64_t)count;
        else if (c == '$') { l->y += (int64_t)count; l->x = l->x0; }
        else if (c == '!') { l->done = 1; }
        else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            builder_run(l->x, l->y, count);
            l->x += (int64_t)count;
        } else { l->status = GOL_ERROR_FORMAT; return; }
    }
}

// --- Plaintext .cells and Life 1.05 ---

static void cells_line(const char *s, uint32_t n) {
    Loader *l = loader();
    if (n && s[0] == '!') { comment_append(s + 1 + (n > 1 && s[1] == ' '), n - 1 - (n > 1 && s[1] == ' ')); return; }
    for (uint32_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c == 'O' || c == '*') builder_set(l->x0 + (int64_t)i, l->y);
        else if (c != '.' && c != ' ' && c != '\t' && c != '\r') { l->status = GOL_ERROR_FORMAT; return; }
    }
    ++l->y;
}

static void life105_line(const char *s, uint32_t n) {
    Loader *l = loader();
    if (n && s[0] == '#') {
        if (starts(s, n, "#Life")) return;
        if (n > 1 && (s[1] == 'D' || s[1] == 'C')) { comment_append(s + 2 + (n > 2 && s[2] == ' '), n - 2 - (n > 2 && s[2] == ' ')); return; }
        if (n > 1 && s[1] == 'N') { l->rule = rule_life(); l->rule_seen = 1; return; }
        if (n > 1 && s[1] == 'R') { set_rule_text(s + 2, n - 2); return; }
        if (n > 1 && s[1] == 'P') {
            const char *p = s + 2, *end = s + n;
            int64_t x, y;
            if (!parse_int(&p, end, &x) || !parse_int(&p, end, &y)) { l->status = GOL_ERROR_FORMAT; return; }
            l->x0 = x; l->y = y;
        }
        return;
    }
    cells_line(s, n);
}

// --- Life 1.06 ---

static void life106_line(const char *s, uint32_t n) {
    Loader *l = loader();
    if (!n || s[0] == '#') return;
    const char *p = s, *end = s + n;
    int64_t x, y;
    if (!parse_int(&p, end, &x) || !parse_int(&p, end, &y)) {
        p = skip_space(s, end);
        if (p == end || *p == '\r') return;
        l->status = GOL_ERROR_FORMAT; return;
    }
    builder_set(x, y);
}

// --- Macrocell ---
// The line table holds, per node line, a 64-bit word: an 8x8 bitmap for
// level-3 leaves (bit 8*row + column), or our node index otherwise.

GOL_INLINE uint64_t *mc_table(void) { return (uint64_t *)scratch_after_loader(); }

static uint64_t mc_quarter(uint32_t leaf, int q) {
    // 8x8 quarter q (nw, ne, sw, se) of a 16x16 leaf as a bitmap.
    const uint16_t *row = leaf_at(leaf)->row;
    uint64_t bits = 0;
    int r0 = (q >> 1) * 8, c0 = (q & 1) * 8;
    for (int r = 0; r < 8; ++r) bits |= (uint64_t)((row[r0 + r] >> c0) & 0xff) << (8 * r);
    return bits;
}

static uint32_t mc_ref(uint64_t index, uint32_t level, uint64_t *bitmap) {
    // Resolves a child reference; level is the child's level.
    Loader *l = loader();
    if (!index) { if (bitmap) *bitmap = 0; return hl_empty(level < LEAF_LEVEL ? LEAF_LEVEL : level); }
    if (index > l->mc_lines) { l->status = GOL_ERROR_FORMAT; return hl_empty(LEAF_LEVEL); }
    uint64_t v = mc_table()[index - 1];
    if (bitmap) *bitmap = v;
    return (uint32_t)v;
}

static void mc_line(const char *s, uint32_t n) {
    Loader *l = loader();
    Worker *w = coordinator();
    if (!n) return;
    if (s[0] == '[') return;
    if (s[0] == '#') {
        if (n > 1 && s[1] == 'R') set_rule_text(s + 2, n - 2);
        else if (n > 1 && s[1] == 'G') {
            const char *p = s + 2; int64_t g;
            if (parse_int(&p, s + n, &g) && g >= 0) l->generation = (uint64_t)g;
        } else if (n > 1 && (s[1] == 'C' || s[1] == 'N' || s[1] == 'D'))
            comment_append(s + 2 + (n > 2 && s[2] == ' '), n - 2 - (n > 2 && s[2] == ' '));
        return;
    }
    if ((l->mc_lines + 1) * 8 > scratch_free_bytes()) { l->status = GOL_ERROR_TOO_LARGE; return; }
    uint64_t value;
    if (s[0] == '.' || s[0] == '*' || s[0] == '$') {
        uint64_t bits = 0; int r = 0, c = 0;
        for (uint32_t i = 0; i < n; ++i) {
            if (s[i] == '$') { ++r; c = 0; }
            else if (s[i] == '*') { if (r < 8 && c < 8) bits |= 1ull << (8 * r + c); ++c; }
            else if (s[i] == '.') ++c;
            else if (s[i] == '\r' || s[i] == ' ') continue;
            else { l->status = GOL_ERROR_FORMAT; return; }
        }
        value = bits;
        l->mc_root_level = 3;
    } else {
        const char *p = s, *end = s + n;
        int64_t level, c[4];
        if (!parse_int(&p, end, &level) || level < 4 || level > MAX_LEVEL) { l->status = level > MAX_LEVEL ? GOL_ERROR_TOO_LARGE : GOL_ERROR_FORMAT; return; }
        for (int q = 0; q < 4; ++q)
            if (!parse_int(&p, end, &c[q]) || c[q] < 0) { l->status = GOL_ERROR_FORMAT; return; }
        if (level == 4) {
            uint64_t b[4];
            for (int q = 0; q < 4; ++q) mc_ref((uint64_t)c[q], 3, &b[q]);
            uint16_t rows[16];
            for (int r = 0; r < 8; ++r) {
                rows[r] = (uint16_t)(((b[0] >> (8 * r)) & 0xff) | (((b[1] >> (8 * r)) & 0xff) << 8));
                rows[8 + r] = (uint16_t)(((b[2] >> (8 * r)) & 0xff) | (((b[3] >> (8 * r)) & 0xff) << 8));
            }
            value = hl_leaf(w, rows);
        } else {
            uint32_t k[4];
            for (int q = 0; q < 4; ++q) k[q] = mc_ref((uint64_t)c[q], (uint32_t)level - 1, 0);
            value = hl_node(w, k[0], k[1], k[2], k[3], (uint32_t)level);
        }
        l->mc_root_level = (uint32_t)level;
    }
    if (l->status) return;
    mc_table()[l->mc_lines++] = value;
    l->mc_root = (uint32_t)value;
    if (hl_memory_failed()) l->status = GOL_ERROR_MEMORY;
}

static void dispatch_line(const char *s, uint32_t n) {
    Loader *l = loader();
    if (n && s[n - 1] == '\r') --n;
    switch (l->format) {
    case FORMAT_RLE: if (!l->done) rle_line(s, n); break;
    case FORMAT_MC: mc_line(s, n); break;
    case FORMAT_LIFE105: life105_line(s, n); break;
    case FORMAT_LIFE106: life106_line(s, n); break;
    case FORMAT_CELLS: cells_line(s, n); break;
    }
}

int load_feed(uint32_t length) {
    Loader *l = loader();
    if (!l->active) return GOL_ERROR_ARGUMENT;
    if (length > TRANSFER_BYTES) return GOL_ERROR_ARGUMENT;
    const char *s = (const char *)transfer();
    if (l->format == FORMAT_AUTO) {
        l->format = detect(s, length);
        if (l->format == FORMAT_MC) l->mc_lines = 0;
    }
    for (uint32_t i = 0; i < length && !l->status; ++i) {
        char c = s[i];
        if (c == '\n') {
            dispatch_line(l->line, l->line_length);
            l->line_length = 0;
        } else if (l->line_length < LINE_MAX) l->line[l->line_length++] = c;
        else if (l->format == FORMAT_RLE && l->in_body) {
            // Long RLE body lines are fine: process the buffered part.
            dispatch_line(l->line, l->line_length);
            l->line_length = 0;
            l->line[l->line_length++] = c;
        } else { l->status = GOL_ERROR_FORMAT; }
    }
    return (int)l->status;
}

// Finishes loading. On success the pattern is in the loader's root.
int load_end(void) {
    Loader *l = loader();
    if (!l->active) return GOL_ERROR_ARGUMENT;
    if (!l->status && l->line_length) { dispatch_line(l->line, l->line_length); l->line_length = 0; }
    if (!l->status) {
        if (l->format == FORMAT_MC) {
            if (!l->mc_lines) l->status = GOL_ERROR_FORMAT;
            else if (l->mc_root_level <= 4) {
                // An 8x8 or 16x16 root, centred on the origin like larger roots.
                Worker *w = coordinator();
                Universe u = {hl_empty(6), 6, 0};
                uint32_t size = l->mc_root_level == 3 ? 8 : 16;
                int64_t offset = -(int64_t)size / 2;
                for (uint32_t y = 0; y < size; ++y)
                    for (uint32_t x = 0; x < size; ++x) {
                        int alive = l->mc_root_level == 3
                            ? (int)((mc_table()[l->mc_lines - 1] >> (8 * y + x)) & 1)
                            : (leaf_at(l->mc_root)->row[y] >> x) & 1;
                        if (alive) u.root = hl_set_cell(w, u.root, u.level, offset + x, offset + y, 1);
                    }
                l->root = u.root; l->root_level = u.level;
            } else {
                Universe u = {l->mc_root, l->mc_root_level, 0};
                Worker *w = coordinator();
                while (u.level < 6) { u.root = hl_expand(w, u.root, u.level); ++u.level; }
                l->root = u.root; l->root_level = u.level;
            }
            engine()->root_node[l->root_handle] = l->root;
        } else builder_flush();
    }
    if (!l->status && hl_memory_failed()) l->status = GOL_ERROR_MEMORY;
    return (int)l->status;
}

uint32_t load_root(void) { return loader()->root; }
uint32_t load_root_level(void) { return loader()->root_level; }

// Replaces the universe with the loaded pattern (rule and generation too).
int load_commit(void) {
    Engine *e = engine();
    Loader *l = loader();
    if (!l->active || l->status) return GOL_ERROR_ARGUMENT;
    if (!rule_equal(&l->rule, &e->rule)) hl_set_rule(&l->rule);
    e->universe.root = l->root;
    e->universe.level = l->root_level;
    e->universe.generation = l->generation;
    hl_shrink(coordinator(), &e->universe);
    root_release(l->root_handle);
    l->active = 0;
    return GOL_OK;
}

void load_cancel(void) {
    Loader *l = loader();
    if (l->active) root_release(l->root_handle);
    l->active = 0;
}

// The loader state is only valid until the next load or save.
const char *load_comment(uint32_t *length) { *length = loader()->comment_length; return loader()->comment; }
const Rule *load_rule(void) { return &loader()->rule; }
uint32_t load_format(void) { return loader()->format; }

// ---- Writing ----------------------------------------------------------------------------------

#if GOL_WASM
IMPORT(host_write) void host_write(uint32_t pointer, uint32_t length);
#else
void (*gol_native_write)(const uint8_t *data, uint32_t length);
static void host_write(uint32_t pointer, uint32_t length) { if (gol_native_write) gol_native_write(mem_at(pointer), length); }
#endif

typedef struct Writer {
    uint32_t length;
    uint32_t column;   // RLE line wrapping
} Writer;

// The writer's buffer is the transfer buffer; its state starts the reader area.
GOL_INLINE Writer *writer(void) { return (Writer *)reader_area(); }

static void w_flush(void) {
    Writer *wr = writer();
    if (wr->length) host_write((uint32_t)mem_offset(transfer()), wr->length);
    wr->length = 0;
}
static void w_bytes(const char *s, uint32_t n) {
    Writer *wr = writer();
    for (uint32_t i = 0; i < n; ++i) {
        if (wr->length == TRANSFER_BYTES) w_flush();
        transfer()[wr->length++] = (uint8_t)s[i];
    }
}
static void w_text(const char *s) { uint32_t n = 0; while (s[n]) ++n; w_bytes(s, n); }
static void w_int(int64_t v) {
    char buf[24]; int n = 0;
    uint64_t u = v < 0 ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    do { buf[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) buf[n++] = '-';
    char out[24];
    for (int i = 0; i < n; ++i) out[i] = buf[n - 1 - i];
    w_bytes(out, (uint32_t)n);
}
static void w_rule(void) {
    char buf[64];
    size_t n = rule_format(&engine()->rule, buf, sizeof buf);
    w_bytes(buf, (uint32_t)n);
}

// Collects the leaves of one 16-row band (leaf row `ly`, relative to the
// root's north-west corner) in x order into `out`.
typedef struct BandLeaf { uint64_t lx; uint32_t leaf; uint32_t pad; } BandLeaf;

static void band(uint32_t node, uint32_t level, uint64_t nx, uint64_t ny, uint64_t ly, BandLeaf *out, uint64_t *count, uint64_t cap) {
    if (!hl_population(node, level)) return;
    if (level == LEAF_LEVEL) { if (*count < cap) { out[*count].lx = nx; out[*count].leaf = node; ++*count; } return; }
    uint64_t half = (uint64_t)1 << (level - 1 - LEAF_LEVEL);  // in leaves
    const Node *n = node_at(node);
    bool south = ly >= ny + half;
    uint64_t y = south ? ny + half : ny;
    band(n->child[south ? 2 : 0], level - 1, nx, y, ly, out, count, cap);
    band(n->child[south ? 3 : 1], level - 1, nx + half, y, ly, out, count, cap);
}

// Visits live cells row by row, calling emit(run) for runs of live cells.

static void rle_run(int64_t x, int64_t y, uint64_t length, void *ctx);
static void cells_run(int64_t x, int64_t y, uint64_t length, void *ctx);
static void life106_run(int64_t x, int64_t y, uint64_t length, void *ctx);

static void emit_run(int sink, int64_t x, int64_t y, uint64_t length, void *ctx) {
    switch (sink) {
    case RUN_RLE: rle_run(x, y, length, ctx); break;
    case RUN_CELLS: cells_run(x, y, length, ctx); break;
    case RUN_LIFE106: life106_run(x, y, length, ctx); break;
    case RUN_MOVE: edit_move_run(x, y, length, ctx); break;
    case RUN_LIST: edit_list_run(x, y, length, ctx); break;
    default: break;
    }
}

int for_each_row(uint32_t root, uint32_t level, int64_t x0, int64_t y0, int64_t x1, int64_t y1, int sink, void *ctx) {
    int64_t half = (int64_t)1 << (level - 1);
    BandLeaf *buf = (BandLeaf *)(reader_area() + 64);
    uint64_t cap = (reader_bytes() - 64) / sizeof(BandLeaf);
    for (int64_t by = (y0 + half) >> 4; by <= (y1 + half) >> 4; ++by) {
        uint64_t count = 0;
        band(root, level, 0, 0, (uint64_t)by, buf, &count, cap);
        if (count == cap) return GOL_ERROR_TOO_LARGE;
        for (int r = 0; r < 16; ++r) {
            int64_t y = by * 16 + r - half;
            if (y < y0 || y > y1) continue;
            int64_t run_start = 0; uint64_t run = 0;
            for (uint64_t i = 0; i < count; ++i) {
                uint16_t bits = leaf_at(buf[i].leaf)->row[r];
                int64_t base = (int64_t)(buf[i].lx * 16) - half;
                while (bits) {
                    int b = __builtin_ctz(bits);
                    int64_t x = base + b;
                    if (run && x == run_start + (int64_t)run) ++run;
                    else { if (run) emit_run(sink, run_start, y, run, ctx); run_start = x; run = 1; }
                    bits &= (uint16_t)(bits - 1);
                }
            }
            if (run) emit_run(sink, run_start, y, run, ctx);
        }
        (void)x0; (void)x1;
    }
    return GOL_OK;
}

typedef struct RleState { int64_t x0, y0, cx, cy; } RleState;

static void rle_token(uint64_t count, char tag) {
    char buf[24]; int n = 0;
    if (count > 1) {
        uint64_t u = count; char rev[24]; int m = 0;
        do { rev[m++] = (char)('0' + u % 10); u /= 10; } while (u);
        while (m) buf[n++] = rev[--m];
    }
    buf[n++] = tag;
    Writer *wr = writer();
    if (wr->column + (uint32_t)n > 70) { w_bytes("\n", 1); wr->column = 0; }
    w_bytes(buf, (uint32_t)n);
    wr->column += (uint32_t)n;
}

static void rle_run(int64_t x, int64_t y, uint64_t length, void *ctx) {
    RleState *s = ctx;
    if (y > s->cy) { rle_token((uint64_t)(y - s->cy), '$'); s->cy = y; s->cx = s->x0; }
    if (x > s->cx) rle_token((uint64_t)(x - s->cx), 'b');
    rle_token(length, 'o');
    s->cx = x + (int64_t)length;
}

static void cells_run(int64_t x, int64_t y, uint64_t length, void *ctx) {
    RleState *s = ctx;
    while (s->cy < y) { w_bytes("\n", 1); ++s->cy; s->cx = s->x0; }
    while (s->cx < x) { w_bytes(".", 1); ++s->cx; }
    for (uint64_t i = 0; i < length; ++i) w_bytes("O", 1);
    s->cx = x + (int64_t)length;
}

static void life106_run(int64_t x, int64_t y, uint64_t length, void *ctx) {
    (void)ctx;
    for (uint64_t i = 0; i < length; ++i) { w_int(x + (int64_t)i); w_bytes(" ", 1); w_int(y); w_bytes("\n", 1); }
}

// --- Macrocell writer ---
// Dedupe maps in the scratch region: node index -> line, and 8x8 bitmap -> line.

typedef struct McMap { uint64_t key; uint64_t line; } McMap;
typedef struct McState { McMap *nodes, *leaves; uint64_t mask; uint64_t lines; int failed; } McState;

static uint64_t *mc_slot(McState *st, McMap *m, uint64_t key) {
    uint64_t h = (uint64_t)mix64(key) & st->mask;
    for (;;) {
        if (!m[h].line) { m[h].key = key; return &m[h].line; }
        if (m[h].key == key) return &m[h].line;
        h = (h + 1) & st->mask;
    }
}

static uint64_t mc_leaf8(McState *st, uint64_t bits) {
    if (!bits) return 0;
    uint64_t *slot = mc_slot(st, st->leaves, bits);
    if (*slot) return *slot;
    for (int r = 0; r < 8; ++r) {
        uint8_t row = (uint8_t)(bits >> (8 * r));
        int last = 7;
        while (last >= 0 && !((row >> last) & 1)) --last;
        for (int c = 0; c <= last; ++c) w_bytes((row >> c) & 1 ? "*" : ".", 1);
        w_bytes("$", 1);
    }
    w_bytes("\n", 1);
    *slot = ++st->lines;
    if (st->lines * 2 > st->mask) st->failed = 1;
    return *slot;
}

static uint64_t mc_node(McState *st, uint32_t node, uint32_t level) {
    if (st->failed || !hl_population(node, level)) return 0;
    uint64_t key = node;
    uint64_t *slot = mc_slot(st, st->nodes, key);
    if (*slot) return *slot;
    uint64_t c[4];
    if (level == LEAF_LEVEL) for (int q = 0; q < 4; ++q) c[q] = mc_leaf8(st, mc_quarter(node, q));
    else { const Node *n = node_at(node); for (int q = 0; q < 4; ++q) c[q] = mc_node(st, n->child[q], level - 1); }
    if (st->failed) return 0;
    slot = mc_slot(st, st->nodes, key);  // the map did not move, but be explicit
    w_int(level);
    for (int q = 0; q < 4; ++q) { w_bytes(" ", 1); w_int((int64_t)c[q]); }
    w_bytes("\n", 1);
    *slot = ++st->lines;
    if (st->lines * 2 > st->mask) st->failed = 1;
    return *slot;
}

int save_pattern(uint32_t format, uint32_t root, uint32_t level, uint64_t generation) {
    Writer *wr = writer();
    wr->length = 0; wr->column = 0;
    int64_t x0, y0, x1, y1;
    bool any = hl_bounds(root, level, &x0, &y0, &x1, &y1);
    int status = GOL_OK;
    switch (format) {
    case FORMAT_RLE: {
        if (!any) { x0 = y0 = 0; x1 = y1 = -1; }
        w_text("#CXRLE Pos="); w_int(x0); w_bytes(",", 1); w_int(y0);
        if (generation) { w_text(" Gen="); w_int((int64_t)generation); }
        w_bytes("\n", 1);
        w_text("x = "); w_int(x1 - x0 + 1); w_text(", y = "); w_int(y1 - y0 + 1); w_text(", rule = "); w_rule(); w_bytes("\n", 1);
        RleState s = {x0, y0, x0, y0};
        if (any) status = for_each_row(root, level, x0, y0, x1, y1, RUN_RLE, &s);
        w_bytes("!\n", 2);
        break;
    }
    case FORMAT_CELLS: {
        w_text("!Name: pattern\n!Rule: "); w_rule(); w_bytes("\n", 1);
        RleState s = {x0, y0, x0, y0};
        if (any) { status = for_each_row(root, level, x0, y0, x1, y1, RUN_CELLS, &s); w_bytes("\n", 1); }
        break;
    }
    case FORMAT_LIFE106:
        w_text("#Life 1.06\n");
        if (any) status = for_each_row(root, level, x0, y0, x1, y1, RUN_LIFE106, 0);
        break;
    case FORMAT_MC: {
        w_text("[M2] (Game of Life)\n#R "); w_rule(); w_bytes("\n", 1);
        if (generation) { w_text("#G "); w_int((int64_t)generation); w_bytes("\n", 1); }
        McState st;
        uint64_t bytes = reader_bytes() - 64, entries = 1;
        while (entries * 2 * 2 * sizeof(McMap) <= bytes) entries *= 2;
        st.nodes = (McMap *)(reader_area() + 64);
        st.leaves = st.nodes + entries;
        st.mask = entries - 1;
        st.lines = 0; st.failed = 0;
        gol_memset(st.nodes, 0, entries * 2 * sizeof(McMap));
        if (any) mc_node(&st, root, level);
        if (st.failed) status = GOL_ERROR_TOO_LARGE;
        break;
    }
    default: status = GOL_ERROR_ARGUMENT;
    }
    w_flush();
    return status;
}

// ---- Builder access for editing (edit.c) ---------------------------------------------

void load_set_offset(int64_t dx, int64_t dy) { loader()->offset_x = dx; loader()->offset_y = dy; }
void load_run(int64_t x, int64_t y, uint64_t count) { builder_run(x, y, count); }
void load_cell(int64_t x, int64_t y) { builder_set(x, y); }
int load_status(void) { return (int)loader()->status; }
uint32_t load_handle(void) { return loader()->root_handle; }
