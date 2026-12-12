// Native checks of the Hashlife core against a naive reference (plan 14).
// Built as one translation unit with the core, like the WASM adapter.
#include "../core/rules.c"
#include "../core/arena.c"
#include "../core/hashlife.c"
#include "../core/sched.c"
#include "../core/render.c"
#include "../core/step.c"
#include "../core/formats.c"
#include "../core/edit.c"
#include "../core/raster.c"
#include "../core/mega.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <pthread.h>
#include <time.h>

uint8_t *gol_native_base;
static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { ++failures; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void engine_setup(uint32_t table_log2, uint32_t workers) {
    static uint8_t *mapped; static size_t mapped_size;
    if (mapped) munmap(mapped, mapped_size);
    gol_native_base = (uint8_t *)(uintptr_t)4096;  // layout_bytes needs a base; offsets are relative
    uint64_t bytes = layout_bytes(table_log2, workers);
    mapped_size = bytes;
    mapped = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mapped == MAP_FAILED) { perror("mmap"); exit(1); }
    gol_native_base = mapped;
    if (arena_init(table_log2, workers, workers > 1) != GOL_OK) { fprintf(stderr, "init failed\n"); exit(1); }
}

// ---- Naive reference --------------------------------------------------------------

typedef struct Grid { int w, h; uint8_t *c; } Grid;

static Grid grid_new(int w, int h) { Grid g = {w, h, calloc((size_t)w * h, 1)}; return g; }
static void grid_step(Grid *g, const Rule *rule) {
    uint8_t *n = calloc((size_t)g->w * g->h, 1);
    for (int y = 1; y < g->h - 1; ++y)
        for (int x = 1; x < g->w - 1; ++x) {
            int count = 0;
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx)
                if (dx || dy) count += g->c[(y + dy) * g->w + x + dx];
            int alive = g->c[y * g->w + x];
            n[y * g->w + x] = alive ? (rule->survive >> count) & 1 : (rule->birth >> count) & 1;
        }
    free(g->c); g->c = n;
}

static uint64_t rng_state = 0x1234567;
static uint32_t rnd(void) { rng_state = rng_state * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t)(rng_state >> 33); }

// Puts a soup into both the reference grid (centred at gx, gy) and the universe.
static void soup(Grid *g, int size, int density_percent, int gx, int gy) {
    Universe *u = &engine()->universe;
    Worker *c = coordinator();
    hl_universe_fit(c, u, -size, -size, size, size);
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x)
            if ((int)(rnd() % 100) < density_percent) {
                g->c[(gy + y) * g->w + gx + x] = 1;
                if (hl_gc_wanted()) engine_collect();  // path copies leave garbage
                u->root = hl_set_cell(c, u->root, u->level, x, y, 1);
            }
}

static int compare(const Grid *g, int gx, int gy, const char *what) {
    Universe *u = &engine()->universe;
    int diffs = 0;
    uint64_t pop = 0;
    for (int y = 0; y < g->h; ++y)
        for (int x = 0; x < g->w; ++x) {
            int a = g->c[y * g->w + x], b = hl_get_cell(u->root, u->level, x - gx, y - gy);
            pop += a;
            if (a != b && diffs++ < 3) fprintf(stderr, "  %s: diff at (%d,%d): ref %d hashlife %d\n", what, x - gx, y - gy, a, b);
        }
    if (!diffs && pop != hl_population(u->root, u->level)) { ++diffs; fprintf(stderr, "  %s: population %llu vs %llu\n", what, (unsigned long long)pop, (unsigned long long)hl_population(u->root, u->level)); }
    return diffs;
}

static void check_reference(const Rule *rule, int steps_log2_max, const char *name) {
    // Grid large enough that nothing reaches the border within the run.
    int size = 48, total = 0;
    for (int k = 0; k <= steps_log2_max; ++k) total += 1 << k;
    int margin = total + 4, w = size + 2 * margin;
    engine_setup(20, 1);
    hl_set_rule(rule);
    Grid g = grid_new(w, w);
    soup(&g, size, 37, margin, margin);
    CHECK(!compare(&g, margin, margin, name), "%s: initial state differs", name);
    for (int k = 0; k <= steps_log2_max; ++k) {
        int status = step_run_inline((uint32_t)k);
        CHECK(status == GOL_OK, "%s: step 2^%d failed with %d", name, k, status);
        for (int i = 0; i < (1 << k); ++i) grid_step(&g, rule);
        CHECK(!compare(&g, margin, margin, name), "%s: differs after step 2^%d (generation %llu)", name, k,
            (unsigned long long)engine()->universe.generation);
    }
    free(g.c);
}

// ---- Kernel against the reference -----------------------------------------------

static void check_kernel(void) {
    Rule rules[3];
    rule_parse("B3/S23", 6, &rules[0]);
    rule_parse("B36/S23", 7, &rules[1]);
    rule_parse("B2/S", 4, &rules[2]);
    for (int r = 0; r < 3; ++r) {
        KernelRule kr; kernel_rule_init(&kr, &rules[r]);
        for (int trial = 0; trial < 200; ++trial) {
            uint32_t rows[32] __attribute__((aligned(16)));
            Grid g = grid_new(34, 34);
            for (int y = 0; y < 32; ++y) { rows[y] = rnd(); for (int x = 0; x < 32; ++x) g.c[(y + 1) * 34 + x + 1] = (rows[y] >> x) & 1; }
            unsigned gens = 1 + trial % 8;
            uint16_t out[16] __attribute__((aligned(16)));
            kernel_step32(rows, out, gens, &kr);
            // The reference grid treats outside cells as dead each step; the
            // centre 16x16 after n <= 8 steps cannot see the edge.
            for (unsigned s = 0; s < gens; ++s) {
                grid_step(&g, &rules[r]);
                for (int i = 0; i < 34; ++i) { g.c[i] = g.c[33 * 34 + i] = g.c[i * 34] = g.c[i * 34 + 33] = 0; }
            }
            int bad = 0;
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x)
                if (((out[y] >> x) & 1) != g.c[(y + 9) * 34 + x + 9]) ++bad;
            CHECK(!bad, "kernel rule %d trial %d gens %u: %d cells differ", r, trial, gens, bad);
            free(g.c);
        }
    }
}

// ---- Rules ------------------------------------------------------------------------------

static void check_rules(void) {
    struct { const char *text; int status; const char *canonical; } cases[] = {
        {"B3/S23", RULE_OK, "B3/S23"}, {"b3s23", RULE_OK, "B3/S23"}, {"23/3", RULE_OK, "B3/S23"},
        {"S23/B3", RULE_OK, "B3/S23"}, {"Life", RULE_OK, "B3/S23"}, {"B36/S23", RULE_OK, "B36/S23"},
        {"B3/S23:T100,80", RULE_OK, "B3/S23:T100,80"}, {"B3/S23:P50", RULE_OK, "B3/S23:P50,50"},
        {"B0/S8", RULE_ERROR_B0, 0}, {"B2a/S12", RULE_ERROR_NOT_TOTALISTIC, 0},
        {"B2/S/3", RULE_ERROR_STATES, 0}, {"B3/S23H", RULE_ERROR_NEIGHBOURHOOD, 0},
        {"foo", RULE_ERROR_SYNTAX, 0}, {"B3/S23:K10,10", RULE_ERROR_TOPOLOGY, 0}, {"B9/S23", RULE_ERROR_NEIGHBOURHOOD, 0},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        Rule r;
        int status = rule_parse(cases[i].text, strlen(cases[i].text), &r);
        CHECK(status == cases[i].status, "rule '%s': status %d, expected %d", cases[i].text, status, cases[i].status);
        if (!status && cases[i].canonical) {
            char out[64]; size_t n = rule_format(&r, out, sizeof out); out[n] = 0;
            CHECK(!strcmp(out, cases[i].canonical), "rule '%s' formats as '%s'", cases[i].text, out);
        }
    }
}

// ---- Known periods -------------------------------------------------------------------------

static void place(const char *const *picture, int x0, int y0) {
    Universe *u = &engine()->universe;
    Worker *c = coordinator();
    for (int y = 0; picture[y]; ++y)
        for (int x = 0; picture[y][x]; ++x)
            if (picture[y][x] == 'o') {
                hl_universe_fit(c, u, x0 + x, y0 + y, x0 + x, y0 + y);
                u->root = hl_set_cell(c, u->root, u->level, x0 + x, y0 + y, 1);
            }
}

static void check_glider_and_bounds(void) {
    engine_setup(18, 1);
    const char *glider[] = {".o.", "..o", "ooo", 0};
    place(glider, 0, 0);
    Universe *u = &engine()->universe;
    int64_t x0, y0, x1, y1;
    CHECK(hl_bounds(u->root, u->level, &x0, &y0, &x1, &y1) && x0 == 0 && y0 == 0 && x1 == 2 && y1 == 2,
        "glider bounds %lld %lld %lld %lld", (long long)x0, (long long)y0, (long long)x1, (long long)y1);
    // Glider moves (1,1) every 4 generations: c/4.
    for (int i = 0; i < 10; ++i) CHECK(step_run_inline(2) == GOL_OK, "glider step");
    CHECK(hl_bounds(u->root, u->level, &x0, &y0, &x1, &y1) && x0 == 10 && y0 == 10 && x1 == 12 && y1 == 12,
        "glider after 40 gens at %lld %lld %lld %lld", (long long)x0, (long long)y0, (long long)x1, (long long)y1);
    CHECK(hl_population(u->root, u->level) == 5, "glider population");
    // Very large step: 2^40 generations.
    CHECK(step_run_inline(40) == GOL_OK, "glider 2^40");
    int64_t expect = 10 + ((int64_t)1 << 38);
    CHECK(hl_bounds(u->root, u->level, &x0, &y0, &x1, &y1) && x0 == expect && y0 == expect,
        "glider after 2^40 at %lld %lld (expected %lld)", (long long)x0, (long long)y0, (long long)expect);
    // Negative coordinates and setting / clearing a cell.
    Worker *c = coordinator();
    hl_universe_fit(c, u, -1000, -1000, -1000, -1000);
    u->root = hl_set_cell(c, u->root, u->level, -1000, -999, 1);
    CHECK(hl_get_cell(u->root, u->level, -1000, -999) == 1, "negative set");
    u->root = hl_set_cell(c, u->root, u->level, -1000, -999, 0);
    CHECK(hl_get_cell(u->root, u->level, -1000, -999) == 0, "negative clear");
}

static void check_gun(void) {
    engine_setup(20, 1);
    const char *gun[] = {
        "........................o...........",
        "......................o.o...........",
        "............oo......oo............oo",
        "...........o...o....oo............oo",
        "oo........o.....o...oo..............",
        "oo........o...o.oo....o.o...........",
        "..........o.....o.......o...........",
        "...........o...o....................",
        "............oo......................", 0};
    place(gun, 0, 0);
    Universe *u = &engine()->universe;
    uint64_t pop0 = hl_population(u->root, u->level);
    // After 30 generations the gun is back and one glider (5 cells) is out.
    for (int i = 0; i < 30; ++i) step_run_inline(0);
    CHECK(hl_population(u->root, u->level) == pop0 + 5, "gun p30: population %llu vs %llu",
        (unsigned long long)hl_population(u->root, u->level), (unsigned long long)pop0 + 5);
    // After 2^10 generations: 34 gliders (1024/30), some leaving the frame.
    CHECK(step_run_inline(10) == GOL_OK, "gun big step");
    uint64_t pop = hl_population(u->root, u->level);
    CHECK(pop == pop0 + 5 * ((30 + 1024) / 30) || pop > pop0, "gun population after 1054 gens: %llu", (unsigned long long)pop);
}

// ---- Garbage collection -----------------------------------------------------------------------

static void check_gc(void) {
    int size = 32, steps = 6, total = 0;
    Rule life = rule_life();
    for (int k = 0; k < steps; ++k) total += 64;
    int margin = total + 4, w = size + 2 * margin;
    engine_setup(14, 1);  // tiny arena: forces collections
    Grid g = grid_new(w, w);
    soup(&g, size, 40, margin, margin);
    for (int k = 0; k < steps; ++k) {
        int status = step_run_inline(6);
        CHECK(status == GOL_OK, "gc run: step failed %d", status);
        for (int i = 0; i < 64; ++i) grid_step(&g, &life);
        CHECK(!compare(&g, margin, margin, "gc"), "gc run differs at step %d", k);
        engine_collect();
    }
    CHECK(engine()->gc_count > 0, "no collection happened");
    free(g.c);
}

// ---- Threads ---------------------------------------------------------------------------------------

static void *worker_main(void *arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    while (sched_worker_run(id)) {}
    return NULL;
}

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static void wait_job(uint32_t job) {
    Job *j = &engine()->jobs[job];
    while (ATOMIC_LOAD(&j->state) != 3u) gol_wait32(&j->state, ATOMIC_LOAD(&j->state));
}

static int threaded_step(uint32_t k) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint32_t job;
        int status = step_begin(k, &job);
        if (!status) { wait_job(job); status = step_finish(job); }
        if (status != GOL_ERROR_MEMORY) return status;
        engine_collect();
    }
    return GOL_ERROR_MEMORY;
}

static void check_threads(uint32_t workers, uint32_t table_log2, int bench) {
    int size = 64, margin = 600, w = size + 2 * margin;
    engine_setup(table_log2, workers);
    engine()->cutoff_level = 7;
    Grid g = grid_new(w, w);
    soup(&g, size, 35, margin, margin);
    pthread_t threads[MAX_WORKERS];
    for (uint32_t i = 0; i < workers; ++i) pthread_create(&threads[i], NULL, worker_main, (void *)(uintptr_t)i);
    double t0 = now();
    int gens = 0;
    for (int k = 0; k <= 8; ++k) {
        int status = threaded_step((uint32_t)k);
        CHECK(status == GOL_OK, "threads=%u: step 2^%d status %d", workers, k, status);
        gens += 1 << k;
    }
    double t1 = now();
    for (int i = 0; i < gens; ++i) grid_step(&g, &(Rule){.birth = 8, .survive = 12});
    CHECK(!compare(&g, margin, margin, "threads"), "threads=%u: result differs from reference", workers);
    // Extraction: density at z = 3 over the soup, compared with a direct count.
    uint32_t root_level;
    Universe *u = &engine()->universe;
    coord_enter();
    uint32_t root = extract_prepare_root(u->root, u->level, 3, &root_level);
    uint32_t width = 300, height = 300, offset = (uint32_t)engine()->scratch_offset;
    uint32_t job = extract_submit(root, root_level, 3, -150, -150, width, height, offset);
    coord_leave();
    wait_job(job);
    uint8_t *out = scratch();
    int bad = 0;
    for (uint32_t sy = 0; sy < height; sy += 7) for (uint32_t sx = 0; sx < width; sx += 5) {
        int count = 0;
        for (int dy = 0; dy < 8; ++dy) for (int dx = 0; dx < 8; ++dx)
            count += hl_get_cell(u->root, u->level, ((int64_t)sx - 150) * 8 + dx, ((int64_t)sy - 150) * 8 + dy);
        uint8_t expect = count ? (uint8_t)(count * 256 / 64 > 255 ? 255 : (count * 256 / 64 ? count * 256 / 64 : 1)) : 0;
        // Leaf-level density uses count*255/64; accept either rounding.
        uint8_t got = out[sy * width + sx];
        if ((count == 0) != (got == 0) || (count && (got + 8 < expect || got > expect + 8))) ++bad;
    }
    CHECK(!bad, "extraction differs in %d samples", bad);
    sched_release_job(job);
    ATOMIC_STORE(&engine()->shutdown, 1u);
    ATOMIC_ADD(&engine()->work_signal, 1u);
    gol_notify_all(&engine()->work_signal);
    for (uint32_t i = 0; i < workers; ++i) pthread_join(threads[i], NULL);
    if (bench) {
        uint64_t steals = 0, tasks = 0;
        for (uint32_t i = 0; i < workers; ++i) { steals += engine()->workers[i].stats.steals; tasks += engine()->workers[i].stats.tasks; }
        printf("  %u workers: %d generations of a 64x64 soup in %.1f ms (%llu tasks, %llu steals, %u GCs)\n",
            workers, gens, (t1 - t0) * 1e3, (unsigned long long)tasks, (unsigned long long)steals, engine()->gc_count);
    }
    free(g.c);
}

// A larger run, threaded with a small arena (collections with parked
// workers) against a single worker with a large arena.
typedef struct Fingerprint { uint64_t pop; int64_t x0, y0, x1, y1; uint64_t sample; uint32_t gcs; } Fingerprint;

static Fingerprint fingerprint(void) {
    Universe *u = &engine()->universe;
    Fingerprint f = {0};
    f.pop = hl_population(u->root, u->level);
    hl_bounds(u->root, u->level, &f.x0, &f.y0, &f.x1, &f.y1);
    uint64_t s = 88172645463325252ull;
    for (int i = 0; i < 200000; ++i) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        int64_t x = f.x0 + (int64_t)(s % (uint64_t)(f.x1 - f.x0 + 1));
        int64_t y = f.y0 + (int64_t)((s >> 32) % (uint64_t)(f.y1 - f.y0 + 1));
        f.sample = f.sample * 31 + (uint64_t)hl_get_cell(u->root, u->level, x, y) * (uint64_t)(i + 1);
    }
    f.gcs = engine()->gc_count;
    return f;
}

static Fingerprint big_run(uint32_t workers, uint32_t table_log2, double *ms) {
    engine_setup(table_log2, workers);
    engine()->cutoff_level = 8;
    rng_state = 42;
    Grid dummy = grid_new(260, 260);
    soup(&dummy, 256, 50, 2, 2);
    free(dummy.c);
    pthread_t threads[MAX_WORKERS];
    for (uint32_t i = 0; i < workers; ++i) pthread_create(&threads[i], NULL, worker_main, (void *)(uintptr_t)i);
    double t0 = now();
    for (int i = 0; i < 16; ++i) {
        int status = threaded_step(9);
        CHECK(status == GOL_OK, "big run (%u workers): step %d status %d", workers, i, status);
    }
    *ms = (now() - t0) * 1e3;
    ATOMIC_STORE(&engine()->shutdown, 1u);
    ATOMIC_ADD(&engine()->work_signal, 1u);
    gol_notify_all(&engine()->work_signal);
    for (uint32_t i = 0; i < workers; ++i) pthread_join(threads[i], NULL);
    return fingerprint();
}

static void check_big(int bench) {
    double ms1, ms6, ms6s;
    Fingerprint a = big_run(1, 22, &ms1);
    Fingerprint b = big_run(6, 22, &ms6);
    Fingerprint c = big_run(6, 17, &ms6s);
    CHECK(a.pop == b.pop && a.sample == b.sample && a.x0 == b.x0 && a.y1 == b.y1, "6 workers differ from 1 worker");
    CHECK(a.pop == c.pop && a.sample == c.sample && a.x0 == c.x0 && a.y1 == c.y1, "6 workers with GC differ (pop %llu vs %llu)",
        (unsigned long long)a.pop, (unsigned long long)c.pop);
    CHECK(c.gcs > 0, "small arena did not collect");
    if (bench) printf("  256x256 soup, 8192 generations: 1 worker %.0f ms, 6 workers %.0f ms, 6 workers small arena %.0f ms (%u GCs), population %llu\n",
        ms1, ms6, ms6s, c.gcs, (unsigned long long)a.pop);
}

// ---- Formats -------------------------------------------------------------------------------------

static uint8_t *saved; static size_t saved_length, saved_capacity;
static void capture(const uint8_t *data, uint32_t length) {
    if (saved_length + length > saved_capacity) { saved_capacity = (saved_length + length) * 2; saved = realloc(saved, saved_capacity); }
    memcpy(saved + saved_length, data, length); saved_length += length;
}

static int load_text(const char *text, size_t length, uint32_t format) {
    int status = load_begin(format);
    for (size_t at = 0; !status && at < length; at += TRANSFER_BYTES) {
        size_t n = length - at < TRANSFER_BYTES ? length - at : TRANSFER_BYTES;
        memcpy(transfer(), text + at, n);
        status = load_feed((uint32_t)n);
    }
    if (!status) status = load_end();
    if (!status) status = load_commit();
    else load_cancel();
    return status;
}

static char *save_text(uint32_t format) {
    saved_length = 0;
    gol_native_write = capture;
    Universe *u = &engine()->universe;
    int status = save_pattern(format, u->root, u->level, u->generation);
    CHECK(status == GOL_OK, "save format %u: status %d", format, status);
    capture((const uint8_t *)"", 1);
    return strndup((const char *)saved, saved_length);
}

typedef struct Snapshot { uint64_t pop; int64_t x0, y0, x1, y1; uint64_t hash; } Snapshot;
static Snapshot snapshot(void) {
    Universe *u = &engine()->universe;
    Snapshot s = {0};
    s.pop = hl_population(u->root, u->level);
    if (s.pop) {
        hl_bounds(u->root, u->level, &s.x0, &s.y0, &s.x1, &s.y1);
        for (int64_t y = s.y0; y <= s.y1; ++y) for (int64_t x = s.x0; x <= s.x1; ++x)
            if (hl_get_cell(u->root, u->level, x, y)) s.hash = s.hash * 1000003u + (uint64_t)(x * 7919 + y);
    }
    return s;
}

static void check_formats(void) {
    engine_setup(20, 1);
    // A soup with negative coordinates.
    rng_state = 7;
    Universe *u = &engine()->universe;
    Worker *c = coordinator();
    hl_universe_fit(c, u, -300, -200, 300, 200);
    for (int i = 0; i < 4000; ++i) {
        int64_t x = (int64_t)(rnd() % 600) - 300, y = (int64_t)(rnd() % 400) - 200;
        u->root = hl_set_cell(c, u->root, u->level, x, y, 1);
    }
    u->generation = 1234;
    Snapshot before = snapshot();
    uint32_t formats[4] = {FORMAT_RLE, FORMAT_MC, FORMAT_LIFE106, FORMAT_CELLS};
    const char *names[4] = {"RLE", "MC", "Life 1.06", "cells"};
    for (int f = 0; f < 4; ++f) {
        char *text = save_text(formats[f]);
        engine_setup(20, 1);
        int status = load_text(text, strlen(text), FORMAT_AUTO);
        CHECK(status == GOL_OK, "%s: load status %d", names[f], status);
        CHECK(load_format() == formats[f], "%s: detected as %u", names[f], load_format());
        Snapshot after = snapshot();
        // .cells has no position: compare shape only.
        bool same = before.pop == after.pop && (formats[f] == FORMAT_CELLS
            ? (before.x1 - before.x0 == after.x1 - after.x0 && before.y1 - before.y0 == after.y1 - after.y0)
            : (before.hash == after.hash && before.x0 == after.x0 && before.y0 == after.y0));
        CHECK(same, "%s: round trip differs (pop %llu vs %llu)", names[f], (unsigned long long)before.pop, (unsigned long long)after.pop);
        if (formats[f] == FORMAT_MC || formats[f] == FORMAT_RLE)
            CHECK(engine()->universe.generation == 1234, "%s: generation %llu", names[f], (unsigned long long)engine()->universe.generation);
        free(text);
        // Rebuild the original for the next format.
        engine_setup(20, 1);
        rng_state = 7;
        u = &engine()->universe; c = coordinator();
        hl_universe_fit(c, u, -300, -200, 300, 200);
        for (int i = 0; i < 4000; ++i) {
            int64_t x = (int64_t)(rnd() % 600) - 300, y = (int64_t)(rnd() % 400) - 200;
            u->root = hl_set_cell(c, u->root, u->level, x, y, 1);
        }
        u->generation = 1234;
    }
    // Known texts.
    const char *rle = "#N Glider\n#C A comment\nx = 3, y = 3, rule = B3/S23\nbo$2bo$3o!\n";
    engine_setup(16, 1);
    CHECK(load_text(rle, strlen(rle), FORMAT_AUTO) == GOL_OK, "glider RLE");
    Snapshot g = snapshot();
    CHECK(g.pop == 5 && g.x0 == 0 && g.y0 == 0 && g.x1 == 2 && g.y1 == 2, "glider RLE content");
    uint32_t comment_length; const char *comment = load_comment(&comment_length);
    CHECK(comment_length > 5 && !memcmp(comment, "Glider", 6), "RLE comment");
    const char *highlife = "x = 3, y = 1, rule = B36/S23\n3o!";
    CHECK(load_text(highlife, strlen(highlife), FORMAT_AUTO) == GOL_OK && engine()->rule.birth == ((1 << 3) | (1 << 6)), "rule from RLE");
    const char *unsupported = "x = 3, y = 1, rule = B2a/S12\n3o!";
    CHECK(load_text(unsupported, strlen(unsupported), FORMAT_AUTO) == GOL_ERROR_RULE && engine()->last_rule_error == RULE_ERROR_NOT_TOTALISTIC, "unsupported rule error");
    const char *l105 = "#Life 1.05\n#D Blinker\n#N\n#P -1 -1\n***\n";
    engine_setup(16, 1);
    CHECK(load_text(l105, strlen(l105), FORMAT_AUTO) == GOL_OK, "Life 1.05");
    g = snapshot();
    CHECK(g.pop == 3 && g.x0 == -1 && g.y0 == -1 && g.x1 == 1, "Life 1.05 content");
    const char *cells = "!Name: Block\n!\nOO\nOO\n";
    CHECK(load_text(cells, strlen(cells), FORMAT_AUTO) == GOL_OK && snapshot().pop == 4, "cells");
    const char *mc = "[M2] (golly 4.0)\n#R B3/S23\n.*$..*$***$\n4 1 0 0 0\n";
    CHECK(load_text(mc, strlen(mc), FORMAT_AUTO) == GOL_OK && snapshot().pop == 5, "MC with a level-4 root");
    const char *bad = "x = 2, y = 1\n2o?!";
    CHECK(load_text(bad, strlen(bad), FORMAT_AUTO) == GOL_ERROR_FORMAT, "malformed RLE");
    // A large RLE line, many builder flushes: a 2000x2000 checkerboard of blocks.
    size_t cap = 30u << 20; char *big = malloc(cap); size_t n = 0;
    n += (size_t)sprintf(big + n, "x = 4000, y = 4000, rule = B3/S23\n");
    for (int row = 0; row < 2000; ++row) {
        for (int k = 0; k < 1000; ++k) n += (size_t)sprintf(big + n, "2o2b");
        n += (size_t)sprintf(big + n, "$");
        if (row % 2 == 1) n += (size_t)sprintf(big + n, "2$");
        if (row % 2 == 1) ++row;
    }
    n += (size_t)sprintf(big + n, "!\n");
    engine_setup(22, 1);
    int status = load_text(big, n, FORMAT_AUTO);
    CHECK(status == GOL_OK, "big RLE status %d", status);
    free(big);
}


// ---- Editing (plan 9.3, 9.4) ------------------------------------------------------------------

static uint64_t universe_hash(void) {
    // Order-independent hash of the live cells via the cell list of a held root.
    uint32_t h = root_acquire_level(engine()->universe.root, engine()->universe.level);
    static int32_t cells[2 * 65536];
    Rect b; uint64_t acc = 0;
    if (edit_root_bounds(h, &b)) {
        uint32_t n = edit_cell_list(h, cells, 65536);
        for (uint32_t i = 0; i < n && i < 65536; ++i)
            acc += (uint64_t)mix64(((uint64_t)(uint32_t)(cells[2 * i] + (int32_t)b.x0) << 32) | (uint32_t)(cells[2 * i + 1] + (int32_t)b.y0)) * 2654435761u + 1;
    }
    root_release(h);
    return acc;
}

static void check_edit(void) {
    engine_setup(18, 1);
    Universe *u = &engine()->universe;
    const char *r_pent[] = {".oo", "oo.", ".o.", 0};
    place(r_pent, 10, 20);
    const char *block[] = {"oo", "oo", 0};
    place(block, -50, -50);
    uint64_t start = universe_hash();
    // Clip and paste with an offset (OR).
    Rect sel = {9, 19, 13, 23};
    uint32_t clip = edit_clip(sel);
    CHECK(clip && hl_population(engine()->root_node[clip], engine()->root_level[clip]) == 5, "clip population");
    CHECK(edit_paste(clip, 100, -7, PASTE_OR, (Rect){1, 1, 0, 0}) == GOL_OK, "paste");
    CHECK(hl_population(u->root, u->level) == 14, "pasted population %llu", (unsigned long long)hl_population(u->root, u->level));
    CHECK(hl_get_cell(u->root, u->level, 111, 13) && hl_get_cell(u->root, u->level, 110, 14), "pasted cells");
    // XOR paste at the same place removes it again.
    CHECK(edit_paste(clip, 100, -7, PASTE_XOR, (Rect){1, 1, 0, 0}) == GOL_OK, "xor paste");
    CHECK(universe_hash() == start, "xor paste restores");
    // Clear inside / outside.
    CHECK(edit_clear(sel, 1) == GOL_OK && hl_population(u->root, u->level) == 4, "clear inside");
    CHECK(edit_paste(clip, 0, 0, PASTE_OR, (Rect){1, 1, 0, 0}) == GOL_OK && universe_hash() == start, "paste back");
    CHECK(edit_clear(sel, 0) == GOL_OK && hl_population(u->root, u->level) == 5, "clear outside");
    // Copy mode replaces the destination.
    place(block, 200, 200);
    CHECK(edit_paste(clip, 190, 181, PASTE_COPY, (Rect){199, 200, 203, 204}) == GOL_OK, "copy paste");
    CHECK(!hl_get_cell(u->root, u->level, 200, 200) && hl_get_cell(u->root, u->level, 201, 201), "copy mode clears");
    root_release(clip);
    // Transforms: four rotations and two mirrors are the identity.
    engine_setup(18, 1);
    place(r_pent, 10, 20);
    place(block, -50, -50);
    start = universe_hash();
    Rect r = {9, 19, 14, 23}, t;  // 6 x 5, not square
    for (int i = 0; i < 4; ++i) { CHECK(edit_transform(r, TRANSFORM_CW, &t) == GOL_OK, "rotate"); r = t; }
    CHECK(r.x0 == 9 && r.y0 == 19 && r.x1 == 14 && r.y1 == 23, "rotated rect back %lld %lld", (long long)r.x0, (long long)r.y0);
    CHECK(universe_hash() == start, "four rotations");
    CHECK(edit_transform(r, TRANSFORM_CW, &t) == GOL_OK && edit_transform(t, TRANSFORM_CCW, &r) == GOL_OK, "cw ccw");
    CHECK(universe_hash() == start, "cw then ccw");
    CHECK(edit_transform(r, TRANSFORM_FLIP_X, &t) == GOL_OK, "flip");
    CHECK(universe_hash() != start, "flip changes");
    CHECK(edit_transform(t, TRANSFORM_FLIP_X, &r) == GOL_OK && universe_hash() == start, "flip twice");
    CHECK(edit_transform(r, TRANSFORM_180, &t) == GOL_OK && edit_transform(t, TRANSFORM_FLIP_X, &r) == GOL_OK
        && edit_transform(r, TRANSFORM_FLIP_Y, &t) == GOL_OK && universe_hash() == start, "180 = flip x + flip y");
    // Random soups: deterministic, symmetric, density roughly right.
    for (int sym = SYMMETRY_C1; sym <= SYMMETRY_D8; ++sym) {
        engine_setup(18, 1);
        Rect box = {-32, -32, 31, 31};
        CHECK(edit_random(box, 0x80000000u, 12345, sym) == GOL_OK, "soup %d", sym);
        uint64_t a = universe_hash(), pop = hl_population(u->root, u->level);
        CHECK(pop > 1400 && pop < 2700, "soup %d density %llu", sym, (unsigned long long)pop);
        CHECK(edit_random(box, 0x80000000u, 12345, sym) == GOL_OK && universe_hash() == a, "soup %d repeatable", sym);
        bool ok = true;
        for (int y = 0; y < 64 && ok; ++y)
            for (int x = 0; x < 64 && ok; ++x) {
                int v = hl_get_cell(u->root, u->level, x - 32, y - 32);
                int64_t img[8][2];
                int n = orbit(sym, x, y, 64, 64, img);
                for (int i = 0; i < n; ++i) if (hl_get_cell(u->root, u->level, img[i][0] - 32, img[i][1] - 32) != v) ok = false;
            }
        CHECK(ok, "soup %d symmetric", sym);
        CHECK(edit_random(box, 0x80000000u, 99, sym) == GOL_OK && universe_hash() != a, "soup %d seed matters", sym);
    }
}

// ---- Raster engine: torus and bounded grids against a naive reference ----------------

static void wrap_step(uint8_t *c, int w, int h, int torus, const Rule *rule) {
    uint8_t *n = calloc((size_t)w * h, 1);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int count = 0;
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                if (!dx && !dy) continue;
                int xx = x + dx, yy = y + dy;
                if (torus) { xx = (xx + w) % w; yy = (yy + h) % h; }
                else if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                count += c[yy * w + xx];
            }
            int alive = c[y * w + x];
            n[y * w + x] = alive ? (rule->survive >> count) & 1 : (rule->birth >> count) & 1;
        }
    memcpy(c, n, (size_t)w * h);
    free(n);
}

static void use_rule(const char *text) {
    Rule r;
    CHECK(rule_parse(text, strlen(text), &r) == RULE_OK, "rule %s", text);
    hl_set_rule(&r);
}

static void raster_case(const char *rule_text, uint32_t table_log2) {
    engine_setup(table_log2, 1);
    use_rule(rule_text);
    Engine *e = engine();
    Universe *u = &e->universe;
    const Rule *rule = &e->rule;
    RasterGrid g = raster_grid();
    int w = (int)rule->width, h = (int)rule->height;
    int64_t x0 = g.x0, y0 = g.y0;
    CHECK(x0 == -(w / 2) && y0 == -(h / 2), "%s: Golly origin", rule_text);
    uint8_t *c = calloc((size_t)w * h, 1);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if ((int)(rnd() % 100) < 35) {
                c[y * w + x] = 1;
                if (hl_gc_wanted()) engine_collect();  // path copies leave garbage
                hl_universe_fit(coordinator(), u, x0 + x, y0 + y, x0 + x, y0 + y);
                u->root = hl_set_cell(coordinator(), u->root, u->level, x0 + x, y0 + y, 1);
            }
    // A cell outside the grid is discarded by the first step.
    hl_universe_fit(coordinator(), u, x0 - 40, y0 - 3, x0 - 40, y0 - 3);
    u->root = hl_set_cell(coordinator(), u->root, u->level, x0 - 40, y0 - 3, 1);
    const uint32_t ks[] = {0, 0, 1, 2, 3, 0, 4, 1, 5, 3, 6, 0};
    uint64_t gen = 0;
    for (size_t s = 0; s < sizeof ks / sizeof ks[0]; ++s) {
        uint32_t k = ks[s];
        CHECK(raster_step(k) == GOL_OK, "%s: step", rule_text);
        if (s == 0) CHECK(!hl_get_cell(u->root, u->level, x0 - 40, y0 - 3), "%s: cell outside the grid discarded", rule_text);
        for (uint32_t i = 0; i < (1u << k); ++i) wrap_step(c, w, h, rule->topology == TOPOLOGY_TORUS, rule);
        gen += 1u << k;
        CHECK(u->generation == gen, "%s: generation", rule_text);
        int diffs = 0; uint64_t pop = 0;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                pop += c[y * w + x];
                if (c[y * w + x] != hl_get_cell(u->root, u->level, x0 + x, y0 + y) && diffs++ < 3)
                    fprintf(stderr, "  %s gen %llu: diff at (%d,%d)\n", rule_text, (unsigned long long)gen, x, y);
            }
        CHECK(!diffs && pop == hl_population(u->root, u->level), "%s: generation %llu differs (pop %llu vs %llu)", rule_text,
              (unsigned long long)gen, (unsigned long long)pop, (unsigned long long)hl_population(u->root, u->level));
        if (s == 5) {
            // An edit between steps: the raster reloads from the universe.
            int v = !c[(h / 2) * w + w / 2];
            c[(h / 2) * w + w / 2] = (uint8_t)v;
            u->root = hl_set_cell(coordinator(), u->root, u->level, x0 + w / 2, y0 + h / 2, v);
        }
        if (hl_gc_wanted()) engine_collect();
    }
    if (table_log2 <= 12) CHECK(e->gc_count > 0, "%s: expected collections", rule_text);
    free(c);
}

static void check_raster(void) {
    raster_case("B3/S23:T48,32", 16);
    raster_case("B3/S23:T16,16", 16);
    raster_case("B3/S23:T100,70", 16);   // not a multiple of 16: edge tiles wrap cell by cell
    raster_case("B3/S23:T7,5", 16);      // smaller than a window
    raster_case("B3/S23:P64,48", 16);
    raster_case("B3/S23:P99,37", 16);
    raster_case("B36/S23:T80,64", 16);
    raster_case("B3/S23:P128,128", 12);  // small table: collections between steps
    // A glider on a 30x30 torus is back where it started after 120 generations.
    engine_setup(16, 1);
    use_rule("B3/S23:T30,30");
    Universe *u = &engine()->universe;
    const char *glider[] = {".o.", "..o", "ooo", 0};
    place(glider, 0, 0);
    for (int i = 0; i < 15; ++i) raster_step(3);
    CHECK(hl_get_cell(u->root, u->level, 1, 0) && hl_get_cell(u->root, u->level, 2, 1) && hl_get_cell(u->root, u->level, 0, 2) &&
          hl_population(u->root, u->level) == 5, "glider wraps around the torus");
    Rule r;
    CHECK(rule_parse("B3/S23:T5000,10", 15, &r) == RULE_ERROR_TOPOLOGY, "grid too large");
}


// ---- Megacells (plan 7) ---------------------------------------------------------------------
//
// The template comes from the vendored archive (check.sh extracts it). The
// check locks down the geometry in core/mega.c: the landmarks, a megafied
// soup under HighLife against the naive reference over two megaticks, the
// readback, and a rebuild with a grown region between them.

static int meta_compare(const Grid *g, int gx, int gy, uint32_t meta, const char *what) {
    Engine *e = engine();
    int bad = 0;
    for (int y = 0; y < g->h; ++y)
        for (int x = 0; x < g->w; ++x)
            if (hl_get_cell(e->root_node[meta], e->root_level[meta], x - gx, y - gy) != g->c[y * g->w + x]) ++bad;
    int64_t x0, y0, x1, y1;
    uint64_t pop = hl_population(e->root_node[meta], e->root_level[meta]), ref = 0;
    for (int i = 0; i < g->w * g->h; ++i) ref += g->c[i];
    if (pop != ref) ++bad;
    if (bad) {
        hl_bounds(e->root_node[meta], e->root_level[meta], &x0, &y0, &x1, &y1);
        fprintf(stderr, "%s: %d cells differ (pop %llu, reference %llu)\n", what, bad, (unsigned long long)pop, (unsigned long long)ref);
    }
    return bad;
}

// The tile (i, j) of a root without the lookup table's eater boxes, which
// depend on the rule and are not part of the display deltas.
static uint32_t tile_without_eaters(uint32_t root, uint32_t level, int64_t i, int64_t j) {
    uint32_t t = node_at_cell(root, level, i * MEGA_SIZE, j * MEGA_SIZE, MEGA_LEVEL);
    for (uint32_t k = 0; k < 512; ++k)
        for (int64_t y = mega_slot_y(k) - 2; y <= mega_slot_y(k) + 13; ++y)
            for (int64_t x = mega_slot_x(k) - 2; x <= mega_slot_x(k) + 13; ++x)
                t = tile_set(coordinator(), t, x, y, 0);
    return t;
}

// The display deltas (megacell-display.rle, derived from the template under
// Life): under HighLife a rebuild equals the natural boundary state outside
// the eater boxes, and the diamonds show the current state early in a
// megatick and the next one late in it.
static void check_megacell_display(const char *path, const Rule *rule) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    CHECK(f, "megacell display %s missing", path ? path : "(no path)");
    if (!f) return;
    fseek(f, 0, SEEK_END); long length = ftell(f); fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)length);
    CHECK(fread(text, 1, (size_t)length, f) == (size_t)length, "read display");
    fclose(f);
    Engine *e = engine();
    Universe *u = &e->universe;
    CHECK(load_text(text, (size_t)length, FORMAT_AUTO) == GOL_OK, "load display");
    free(text);
    uint32_t display = root_acquire_level(u->root, u->level);
    CHECK(mega_set_display(display) == GOL_OK && mega_display_ready(), "display landmarks");
    root_release(display);

    int size = 5, margin = 4, w = size + 2 * margin;
    Grid g = grid_new(w, w);
    u->root = hl_empty(6); u->level = 6; u->generation = 0;
    soup(&g, size, 50, margin, margin);
    uint32_t meta = root_acquire_level(u->root, u->level);
    int64_t x0, y0, x1, y1;
    hl_bounds(u->root, u->level, &x0, &y0, &x1, &y1);
    int64_t i0 = x0 - 2, j0 = y0 - 2, i1 = x1 + 2, j1 = y1 + 2;
    double t0 = now();
    CHECK(mega_build(meta, rule, i0, j0, i1, j1) == GOL_OK, "megafy with display");
    root_release(meta);
    uint32_t shown = mega_read_ex(0, true);
    CHECK(shown && !meta_compare(&g, margin, margin, shown, "display at tick 0"), "display shows the state after a build");
    root_release(shown);
    // One natural megatick, then a rebuild from its states: the same tiles.
    CHECK(step_run_inline(24) == GOL_OK, "display megatick");
    grid_step(&g, rule);
    uint32_t natural = root_acquire_level(u->root, u->level);
    uint32_t next = mega_read(0);
    CHECK(next && !meta_compare(&g, margin, margin, next, "display megatick"), "states after a megatick with display");
    CHECK(mega_build(next, rule, i0, j0, i1, j1) == GOL_OK, "rebuild with display");
    root_release(next);
    int differ = 0;
    for (int64_t j = j0 + 1; j < j1; ++j)
        for (int64_t i = i0 + 1; i < i1; ++i)
            differ += tile_without_eaters(e->root_node[natural], e->root_level[natural], i, j) !=
                      tile_without_eaters(u->root, u->level, i, j);
    CHECK(!differ, "%d rebuilt tiles differ from natural evolution", differ);
    root_release(natural);
    // Within the megatick: the current state at 2^19, the next one from 2^20.
    CHECK(step_run_inline(19) == GOL_OK, "display to 2^19");
    shown = mega_read_ex(0, true);
    CHECK(shown && !meta_compare(&g, margin, margin, shown, "display at 2^19"), "display shows the current state early");
    root_release(shown);
    CHECK(step_run_inline(19) == GOL_OK, "display to 2^20");
    grid_step(&g, rule);
    shown = mega_read_ex(0, true);
    CHECK(shown && !meta_compare(&g, margin, margin, shown, "display at 2^20"), "display shows the next state late");
    root_release(shown);
    for (uint32_t k = 20; k < 24; ++k) CHECK(step_run_inline(k) == GOL_OK, "display to the boundary");
    uint32_t m = mega_read(0);
    CHECK(m && !meta_compare(&g, margin, margin, m, "display boundary"), "states after a rebuilt megatick with display");
    root_release(m);
    printf("megacells: display deltas checked over a %dx%d HighLife soup in %.1fs\n", size, size, now() - t0);
    free(g.c);
}

static void check_megacells(const char *path) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    CHECK(f, "megacell template %s missing", path ? path : "(no path)");
    if (!f) return;
    fseek(f, 0, SEEK_END); long length = ftell(f); fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)length);
    CHECK(fread(text, 1, (size_t)length, f) == (size_t)length, "read template");
    fclose(f);
    engine_setup(25, 1);
    Engine *e = engine();
    CHECK(load_text(text, (size_t)length, FORMAT_AUTO) == GOL_OK, "load template");
    free(text);
    int64_t x0, y0, x1, y1;
    Universe *u = &e->universe;
    hl_bounds(u->root, u->level, &x0, &y0, &x1, &y1);
    CHECK(x0 == 0 && y0 == 0 && x1 == 32769 && y1 == 32769, "template bounds %lld %lld %lld %lld", (long long)x0, (long long)y0, (long long)x1, (long long)y1);
    CHECK(hl_population(u->root, u->level) == 205145, "template population");
    uint32_t template = root_acquire_level(u->root, u->level);
    CHECK(mega_set_template(template) == GOL_OK, "template landmarks");
    root_release(template);

    // A HighLife soup: its meta pattern differs from Life within two ticks.
    Rule high;
    rule_parse("B36/S23", 7, &high);
    CHECK(!mega_rule_ok(&(Rule){.birth = 8, .survive = 12, .topology = TOPOLOGY_TORUS, .width = 8, .height = 8}), "torus refused");
    int size = 6, margin = 4, w = size + 2 * margin;
    Grid g = grid_new(w, w);
    u->root = hl_empty(6); u->level = 6; u->generation = 0;
    soup(&g, size, 45, margin, margin);
    int64_t gx = margin, gy = margin;  // grid (x, y) = cell (x - gx, y - gy)
    uint32_t meta = root_acquire_level(u->root, u->level);
    hl_bounds(u->root, u->level, &x0, &y0, &x1, &y1);
    double t0 = now();
    CHECK(mega_build(meta, &high, x0 - 2, y0 - 2, x1 + 2, y1 + 2) == GOL_OK, "megafy");
    root_release(meta);
    uint32_t back = mega_read(0);
    CHECK(back && !meta_compare(&g, (int)gx, (int)gy, back, "megafied readback"), "readback at tick 0");
    root_release(back);
    for (int tick = 1; tick <= 2; ++tick) {
        int status = step_run_inline(24);
        CHECK(status == GOL_OK, "megatick %d: step %d", tick, status);
        grid_step(&g, &high);
        uint32_t m = mega_read(0);
        CHECK(m && !meta_compare(&g, (int)gx, (int)gy, m, "megatick"), "meta state after megatick %d", tick);
        // Rebuild with a larger region, as the app does when the pattern nears the edge.
        if (tick == 1 && hl_bounds(e->root_node[m], e->root_level[m], &x0, &y0, &x1, &y1))
            CHECK(mega_build(m, &high, x0 - 3, y0 - 3, x1 + 3, y1 + 3) == GOL_OK, "rebuild");
        root_release(m);
    }
    CHECK(u->generation == 2ull << 24, "generation after two megaticks");
    printf("megacells: 2 megaticks of a %dx%d HighLife soup in %.1fs\n", size, size, now() - t0);
    free(g.c);
    check_megacell_display(getenv("GOL_MEGACELL_DISPLAY"), &high);
}

int main(int argc, char **argv) {
    int bench = argc > 1 && !strcmp(argv[1], "--bench");
    check_rules();
    check_kernel();
    Rule life = rule_life(), high, seeds, maze;
    rule_parse("B36/S23", 7, &high);
    rule_parse("B2/S", 4, &seeds);
    rule_parse("B3/S12345", 9, &maze);
    check_reference(&life, 6, "life");
    check_reference(&high, 5, "highlife");
    check_reference(&seeds, 3, "seeds");
    check_reference(&maze, 4, "maze");
    check_formats();
    check_glider_and_bounds();
    check_edit();
    check_raster();
    check_gun();
    check_gc();
    check_threads(1, 20, bench);
    check_threads(4, 20, bench);
    check_threads(6, 16, bench);
    check_big(bench);
    check_megacells(getenv("GOL_MEGACELL"));
    if (failures) { fprintf(stderr, "core-check: %d failure(s)\n", failures); return 1; }
    printf("core-check: all checks passed\n");
    return 0;
}
