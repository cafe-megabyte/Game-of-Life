// The single translation unit of the engine (plan 11): includes the whole
// core so clang can inline across files (the XCC linker does no LTO), and
// defines the exports JS uses. Every coordinator entry point that creates or
// holds raw node indices runs under coord_enter/coord_leave, so a GC started
// by the compute workers never runs at the same time.
//
// Values that do not fit in 32 bits (generation, population, coordinates)
// cross the boundary as i64, i.e. BigInt in JS (plan 6.1, bounds).
#include "../../core/rules.c"
#include "../../core/arena.c"
#include "../../core/hashlife.c"
#include "../../core/sched.c"
#include "../../core/render.c"
#include "../../core/step.c"
#include "../../core/formats.c"
#include "../../core/edit.c"
#include "../../core/raster.c"
#include "../../core/mega.c"

// The engine never calls libc, but clang may emit calls for struct copies.
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = dst; const uint8_t *s = src;
    while (n--) *d++ = *s++;
    return dst;
}
void *memset(void *dst, int value, size_t n) {
    uint8_t *d = dst;
    while (n--) *d++ = (uint8_t)value;
    return dst;
}
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (; n; --n, ++x, ++y) if (*x != *y) return *x - *y;
    return 0;
}

static int32_t encode_job(int status, uint32_t job) { return status ? -status : (int32_t)job; }

// ---- Lifecycle ------------------------------------------------------------------

EXPORT(abi_version) uint32_t abi_version(void) { return GOL_ABI_VERSION; }
EXPORT(threads_supported) uint32_t threads_supported(void) { return GOL_THREADS; }

// The memory must be at least layout_bytes(table_log2, workers) long.
EXPORT(engine_init) int32_t engine_init(uint32_t table_log2, uint32_t workers, uint32_t threaded) {
    return arena_init(table_log2, workers, threaded);
}
EXPORT(worker_stack_top) uint32_t worker_stack_top(uint32_t id) {
    Engine *e = engine();
    return id <= e->worker_count ? e->workers[id].stack_top : 0;
}
EXPORT(worker_run) uint32_t worker_run(uint32_t id) { return sched_worker_run(id); }
EXPORT(engine_shutdown) void engine_shutdown(void) {
    Engine *e = engine();
    ATOMIC_STORE(&e->shutdown, 1u);
    ATOMIC_ADD(&e->work_signal, 1u);
    gol_notify_all(&e->work_signal);
}
EXPORT(transfer_address) uint32_t transfer_address(void) { return (uint32_t)engine()->transfer_offset; }
EXPORT(view_address) uint32_t view_address(uint32_t i) { return (uint32_t)(engine()->view_offset + (uint64_t)i * VIEW_BYTES); }
EXPORT(view_capacity) uint32_t view_capacity(void) { return VIEW_BYTES; }
EXPORT(set_cutoff_level) void set_cutoff_level(uint32_t level) { engine()->cutoff_level = level < 6 ? 6 : level; }

// ---- Jobs and stepping --------------------------------------------------------------

EXPORT(job_state) uint32_t job_state(uint32_t job) { return job < MAX_JOBS ? ATOMIC_LOAD(&engine()->jobs[job].state) : 0; }
EXPORT(job_status) uint32_t job_status(uint32_t job) { return job < MAX_JOBS ? engine()->jobs[job].status : GOL_ERROR_ARGUMENT; }
EXPORT(job_release) void job_release(uint32_t job) { sched_release_job(job); }
EXPORT(job_run_inline) void job_run_inline(uint32_t job) { sched_run_inline(job); }

// Returns a job id, or -status.
// Bounded grids step on the raster (raster_run); Hashlife refuses them.
EXPORT(step_start) int32_t step_start(uint32_t k) {
    if (raster_active()) return -GOL_ERROR_ARGUMENT;
    uint32_t job = 0;
    int status = step_begin(k, &job);
    return encode_job(status, job);
}
EXPORT(step_complete) int32_t step_complete(uint32_t job) { return step_finish(job); }
EXPORT(step_inline) int32_t step_inline(uint32_t k) { return raster_active() ? raster_step(k) : step_run_inline(k); }
EXPORT(raster_run) int32_t raster_run(uint32_t k) { return raster_step(k); }
// The grid of a bounded rule as [x0, y0, x1, y1) in the transfer buffer;
// returns the topology (0 = unbounded plane, 1 = torus, 2 = bounded plane).
EXPORT(grid_info) uint32_t grid_info(void) {
    if (!raster_active()) return 0;
    RasterGrid g = raster_grid();
    int64_t *out = (int64_t *)transfer();
    out[0] = g.x0; out[1] = g.y0; out[2] = g.x1; out[3] = g.y1;
    return engine()->rule.topology;
}
EXPORT(collect) int32_t collect(void) {
    Engine *e = engine();
    for (uint32_t i = 0; i < MAX_JOBS; ++i) if (ATOMIC_LOAD(&e->jobs[i].state) == 2u) return GOL_ERROR_BUSY;
    return engine_collect();
}

// ---- Universe ---------------------------------------------------------------------------

EXPORT(generation) uint64_t generation(void) { return engine()->universe.generation; }
EXPORT(set_generation) void set_generation(uint64_t g) { engine()->universe.generation = g; }
EXPORT(population) uint64_t population(void) {
    Universe *u = &engine()->universe;
    return hl_population(u->root, u->level);
}
EXPORT(universe_level) uint32_t universe_level(void) { return engine()->universe.level; }

static void collect_if_wanted(void) {
    Engine *e = engine();
    if (!hl_gc_wanted()) return;
    for (uint32_t i = 0; i < MAX_JOBS; ++i) if (ATOMIC_LOAD(&e->jobs[i].state) == 2u) return;
    hl_gc(coordinator());
    ATOMIC_STORE(&e->abort_jobs, 0u);
}

EXPORT(get_cell) uint32_t get_cell(int64_t x, int64_t y) {
    coord_enter();
    Universe *u = &engine()->universe;
    uint32_t v = (uint32_t)hl_get_cell(u->root, u->level, x, y);
    coord_leave();
    return v;
}

EXPORT(set_cell) int32_t set_cell(int64_t x, int64_t y, uint32_t value) {
    coord_enter();
    collect_if_wanted();
    Engine *e = engine();
    Universe *u = &e->universe, saved = *u;
    int status = hl_universe_fit(coordinator(), u, x, y, x, y);
    if (!status) u->root = hl_set_cell(coordinator(), u->root, u->level, x, y, (int)value);
    if (!status && hl_memory_failed()) { *u = saved; status = GOL_ERROR_MEMORY; ATOMIC_STORE(&e->abort_jobs, 0u); }
    coord_leave();
    return status;
}

// Writes x0, y0, x1, y1 (i64) to the transfer buffer; returns 0 when empty.
EXPORT(bounds) uint32_t bounds(void) {
    coord_enter();
    Universe *u = &engine()->universe;
    int64_t *out = (int64_t *)transfer();
    uint32_t any = hl_bounds(u->root, u->level, &out[0], &out[1], &out[2], &out[3]);
    coord_leave();
    return any;
}

EXPORT(clear_universe) void clear_universe(void) {
    coord_enter();
    Universe *u = &engine()->universe;
    u->level = 6; u->root = hl_empty(6); u->generation = 0;
    coord_leave();
}

// Rule text in the transfer buffer. Returns 0 or GOL_ERROR_RULE (detail
// from last_rule_error).
EXPORT(set_rule) int32_t set_rule(uint32_t length) {
    Rule r;
    int status = rule_parse((const char *)transfer(), length, &r);
    if (status) { engine()->last_rule_error = (uint32_t)status; return GOL_ERROR_RULE; }
    coord_enter();
    if (!rule_equal(&r, &engine()->rule)) hl_set_rule(&r);
    coord_leave();
    return GOL_OK;
}
EXPORT(last_rule_error) uint32_t last_rule_error(void) { return engine()->last_rule_error; }
// Validates a rule without applying it (catalog filter, UI).
EXPORT(check_rule) int32_t check_rule(uint32_t length) {
    Rule r;
    return rule_parse((const char *)transfer(), length, &r);
}
EXPORT(get_rule) uint32_t get_rule(void) {
    return (uint32_t)rule_format(&engine()->rule, (char *)transfer(), 64);
}

// ---- Roots (history, undo, clipboard, renderer) ---------------------------------------

EXPORT(root_hold) uint32_t root_hold(void) {
    coord_enter();
    Universe *u = &engine()->universe;
    uint32_t h = root_acquire_level(u->root, u->level);
    coord_leave();
    return h;
}
EXPORT(root_drop) void root_drop(uint32_t handle) { coord_enter(); root_release(handle); coord_leave(); }
// A second handle on the same held root (0 if the handle is not held).
EXPORT(root_dup) uint32_t root_dup(uint32_t handle) {
    Engine *e = engine();
    if (!handle || handle >= ROOT_SLOTS || !e->root_count[handle]) return 0;
    coord_enter();
    uint32_t h = root_acquire_level(e->root_node[handle], e->root_level[handle]);
    coord_leave();
    return h;
}
EXPORT(root_population) uint64_t root_population(uint32_t handle) {
    Engine *e = engine();
    if (!handle || handle >= ROOT_SLOTS || !e->root_count[handle]) return 0;
    return hl_population(e->root_node[handle], e->root_level[handle]);
}
// Makes a held root the universe again (rewind, undo, redo).
EXPORT(root_restore) int32_t root_restore(uint32_t handle, uint64_t generation) {
    Engine *e = engine();
    if (!handle || handle >= ROOT_SLOTS || !e->root_count[handle]) return GOL_ERROR_ARGUMENT;
    coord_enter();
    e->universe.root = e->root_node[handle];
    e->universe.level = e->root_level[handle];
    e->universe.generation = generation;
    coord_leave();
    return GOL_OK;
}
EXPORT(root_same) uint32_t root_same(uint32_t a, uint32_t b) {
    Engine *e = engine();
    return a && b && a < ROOT_SLOTS && b < ROOT_SLOTS && e->root_node[a] == e->root_node[b];
}

// ---- Viewport extraction -----------------------------------------------------------------

// Extracts samples at zoom z (each 2^z x 2^z cells) for the rectangle that
// starts at sample (sx0, sy0), into view buffer `buffer`. Returns a job id or
// -status. Without workers, call job_run_inline next.
EXPORT(extract_start) int32_t extract_start(uint32_t z, int64_t sx0, int64_t sy0, uint32_t width, uint32_t height, uint32_t buffer) {
    if ((uint64_t)width * height > VIEW_BYTES || buffer > 1 || z > 62) return -GOL_ERROR_ARGUMENT;
    coord_enter();
    Universe *u = &engine()->universe;
    uint32_t level;
    uint32_t root = extract_prepare_root(u->root, u->level, z, &level);
    uint32_t job = extract_submit(root, level, z, sx0, sy0, width, height, view_address(buffer));
    coord_leave();
    return job == 0xffffffffu ? -GOL_ERROR_BUSY : (int32_t)job;
}

// Extraction from a held root (the megacells' meta pattern).
EXPORT(extract_root_start) int32_t extract_root_start(uint32_t handle, uint32_t z, int64_t sx0, int64_t sy0, uint32_t width, uint32_t height, uint32_t buffer) {
    Engine *e = engine();
    if ((uint64_t)width * height > VIEW_BYTES || buffer > 1 || z > 62) return -GOL_ERROR_ARGUMENT;
    if (!handle || handle >= ROOT_SLOTS || !e->root_count[handle]) return -GOL_ERROR_ARGUMENT;
    coord_enter();
    uint32_t level;
    uint32_t root = extract_prepare_root(e->root_node[handle], e->root_level[handle], z, &level);
    uint32_t job = extract_submit(root, level, z, sx0, sy0, width, height, view_address(buffer));
    coord_leave();
    return job == 0xffffffffu ? -GOL_ERROR_BUSY : (int32_t)job;
}

// ---- Megacells (plan 7) ---------------------------------------------------------------------

static int32_t memory_status(int status) {
    if (status == GOL_ERROR_MEMORY || hl_memory_failed()) { ATOMIC_STORE(&engine()->abort_jobs, 0u); return GOL_ERROR_MEMORY; }
    return status;
}
// Takes the template from a held root (p1megacell.rle loaded with file_load_hold).
EXPORT(mega_template) int32_t mega_template(uint32_t handle) {
    coord_enter(); collect_if_wanted();
    int s = memory_status(mega_set_template(handle));
    coord_leave();
    return s;
}
EXPORT(mega_has_template) uint32_t mega_has_template(void) { return mega_ready(); }
// Takes the display deltas from a held root (megacell-display.rle loaded with file_load_hold).
EXPORT(mega_display) int32_t mega_display(uint32_t handle) {
    coord_enter(); collect_if_wanted();
    int s = memory_status(mega_set_display(handle));
    coord_leave();
    return s;
}
EXPORT(mega_has_display) uint32_t mega_has_display(void) { return mega_display_ready(); }
// Can megacells run the rule in the transfer buffer? 0, or GOL_ERROR_RULE.
EXPORT(mega_check_rule) int32_t mega_check_rule(uint32_t length) {
    Rule r;
    if (rule_parse((const char *)transfer(), length, &r)) return GOL_ERROR_RULE;
    return mega_rule_ok(&r) ? GOL_OK : GOL_ERROR_RULE;
}
// Replaces the universe with megacells (i0..i1) x (j0..j1) running the held
// meta pattern under the rule in the transfer buffer; the generation stays.
EXPORT(mega_build_universe) int32_t mega_build_universe(uint32_t meta, uint32_t rule_length,
        int64_t i0, int64_t j0, int64_t i1, int64_t j1) {
    Rule r;
    if (rule_parse((const char *)transfer(), rule_length, &r)) return GOL_ERROR_RULE;
    coord_enter(); collect_if_wanted();
    Universe saved = engine()->universe;
    int s = memory_status(mega_build(meta, &r, i0, j0, i1, j1));
    if (s) engine()->universe = saved;
    coord_leave();
    return s;
}
// The meta pattern of a held root (0: the universe) as a held root; 0 on
// failure. `shown`: as the diamonds show it instead of the state boats.
EXPORT(mega_read_root) uint32_t mega_read_root(uint32_t handle, uint32_t shown) {
    coord_enter(); collect_if_wanted();
    uint32_t h = mega_read_ex(handle, shown != 0);
    if (memory_status(GOL_OK)) { root_release(h); h = 0; }
    coord_leave();
    return h;
}

// ---- Files ------------------------------------------------------------------------------------

EXPORT(file_load_begin) int32_t file_load_begin(uint32_t format) { coord_enter(); int s = load_begin(format); coord_leave(); return s; }
EXPORT(file_load_feed) int32_t file_load_feed(uint32_t length) { coord_enter(); int s = load_feed(length); coord_leave(); return s; }
EXPORT(file_load_end) int32_t file_load_end(void) { coord_enter(); int s = load_end(); coord_leave(); return s; }
EXPORT(file_load_commit) int32_t file_load_commit(void) { coord_enter(); int s = load_commit(); coord_leave(); return s; }
EXPORT(file_load_cancel) void file_load_cancel(void) { coord_enter(); load_cancel(); coord_leave(); }
EXPORT(file_load_format) uint32_t file_load_format(void) { return load_format(); }
// Copies the file's comment text to the transfer buffer; returns its length.
EXPORT(file_load_comment) uint32_t file_load_comment(void) {
    uint32_t n; const char *c = load_comment(&n);
    if (n > TRANSFER_BYTES) n = TRANSFER_BYTES;
    gol_memcpy(transfer(), c, n);
    return n;
}
EXPORT(file_load_rule) uint32_t file_load_rule(void) { return (uint32_t)rule_format(load_rule(), (char *)transfer(), 64); }
// Streams the universe (or a held root) through host_write.
EXPORT(file_save) int32_t file_save(uint32_t format, uint32_t handle) {
    Engine *e = engine();
    coord_enter();
    uint32_t root = e->universe.root, level = e->universe.level;
    if (handle && handle < ROOT_SLOTS && e->root_count[handle]) { root = e->root_node[handle]; level = e->root_level[handle]; }
    int s = save_pattern(format, root, level, e->universe.generation);
    coord_leave();
    return s;
}

// ---- Editing (plan 9.3, 9.4) -------------------------------------------------------------------

static Rect rect(int64_t x0, int64_t y0, int64_t x1, int64_t y1) { Rect r = {x0, y0, x1, y1}; return r; }
static void write_rect(const Rect *r) {
    int64_t *out = (int64_t *)transfer();
    out[0] = r->x0; out[1] = r->y0; out[2] = r->x1; out[3] = r->y1;
}

// A held root with the cells inside the rectangle (0 on failure).
EXPORT(edit_copy) uint32_t edit_copy(int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    coord_enter(); collect_if_wanted();
    uint32_t h = edit_clip(rect(x0, y0, x1, y1));
    coord_leave();
    return h;
}
EXPORT(edit_clear_rect) int32_t edit_clear_rect(int64_t x0, int64_t y0, int64_t x1, int64_t y1, uint32_t inside) {
    coord_enter(); collect_if_wanted();
    int s = edit_clear(rect(x0, y0, x1, y1), (int)inside);
    coord_leave();
    return s;
}
// Pastes a held root moved by (dx, dy); mode 0 OR, 1 copy (clears the
// destination rectangle first), 2 XOR.
EXPORT(edit_paste_root) int32_t edit_paste_root(uint32_t handle, int64_t dx, int64_t dy, uint32_t mode,
        int64_t x0, int64_t y0, int64_t x1, int64_t y1) {
    coord_enter(); collect_if_wanted();
    int s = edit_paste(handle, dx, dy, (int)mode, rect(x0, y0, x1, y1));
    coord_leave();
    return s;
}
// Rotates or mirrors the rectangle; writes the new rectangle (4 x i64).
EXPORT(edit_turn) int32_t edit_turn(int64_t x0, int64_t y0, int64_t x1, int64_t y1, uint32_t op) {
    coord_enter(); collect_if_wanted();
    Rect out = rect(0, 0, -1, -1);
    int s = edit_transform(rect(x0, y0, x1, y1), (int)op, &out);
    coord_leave();
    write_rect(&out);
    return s;
}
// Random fill or soup: density / 2^32 alive, seed (FNV-1a of the seed text),
// symmetry 0 C1, 1 C2, 2 C4, 3 D2, 4 D4, 5 D8.
EXPORT(edit_random_fill) int32_t edit_random_fill(int64_t x0, int64_t y0, int64_t x1, int64_t y1,
        uint32_t density, uint64_t seed, uint32_t symmetry) {
    coord_enter(); collect_if_wanted();
    int s = edit_random(rect(x0, y0, x1, y1), density, seed, (int)symmetry);
    coord_leave();
    return s;
}
// Bounding box of a held root into the transfer buffer; 0 when empty.
EXPORT(root_bounds) uint32_t root_bounds(uint32_t handle) {
    coord_enter();
    Rect r;
    uint32_t any = edit_root_bounds(handle, &r);
    coord_leave();
    if (any) write_rect(&r);
    return any;
}
// Live cells of a held root as i32 pairs relative to its bounding box, into
// the transfer buffer. Returns the count (larger than fits: not all written).
EXPORT(root_cells) uint32_t root_cells(uint32_t handle) {
    coord_enter();
    uint32_t n = edit_cell_list(handle, (int32_t *)transfer(), TRANSFER_BYTES / 8);
    coord_leave();
    return n;
}
// Keeps the loaded pattern as a held root instead of committing it (paste
// from a file or the clipboard). Returns the handle, 0 on failure.
EXPORT(file_load_hold) uint32_t file_load_hold(void) {
    coord_enter();
    uint32_t h = load_status() ? 0 : root_acquire_level(load_root(), load_root_level());
    load_cancel();
    coord_leave();
    return h;
}

// ---- Statistics -------------------------------------------------------------------------------

// Writes per-worker counters (tasks, steals, steal attempts, serial nodes,
// kernel calls, nodes created, waits; u64 each) to the transfer buffer.
EXPORT(stats) uint32_t stats(void) {
    Engine *e = engine();
    uint64_t *out = (uint64_t *)transfer();
    for (uint32_t i = 0; i <= e->worker_count; ++i) {
        const WorkerStats *s = &e->workers[i].stats;
        uint64_t *o = out + i * 7;
        o[0] = s->tasks; o[1] = s->steals; o[2] = s->steal_attempts; o[3] = s->serial_nodes;
        o[4] = s->kernel_calls; o[5] = s->nodes_created; o[6] = s->waits;
    }
    return e->worker_count + 1;
}
EXPORT(memory_in_use) uint32_t memory_in_use(void) { return ATOMIC_LOAD(&engine()->in_use); }
EXPORT(memory_capacity) uint32_t memory_capacity(void) { return engine()->capacity; }
EXPORT(gc_count) uint32_t gc_count(void) { return engine()->gc_count; }
