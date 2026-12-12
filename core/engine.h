// Shared engine state (plan 6.1). Everything lives in one memory block that
// arena.c partitions statically at init; nothing is allocated afterwards.
#ifndef GOL_ENGINE_H
#define GOL_ENGINE_H

#include "platform.h"
#include "rules.h"
#include "kernel_simd.h"

#define GOL_ABI_VERSION 2u
#define MAX_WORKERS 64u
#define MAX_LEVEL 63u          // root level cap: coordinates fit in i64
#define LEAF_LEVEL 4u          // leaves are 16x16 cells
#define MAX_STEP_LOG2 60u      // k <= 60
#define ALLOC_CHUNK 1024u      // slots a worker takes from the global pool
#define FRAMES_PER_WORKER 4096u
#define DEQUE_CAPACITY 8192u   // power of two
#define WORKER_STACK_BYTES (256u * 1024u)
#define TRANSFER_BYTES (1u << 20)
#define ROOT_SLOTS 4096u
#define VIEW_BYTES (12u << 20)  // one extraction buffer; there are two
#define RASTER_MAX_SIDE 4096u   // torus and bounded grids (plan 6.3)
#define RASTER_MAX_TILES ((RASTER_MAX_SIDE / 16u + 2u) * (RASTER_MAX_SIDE / 16u + 2u))  // tiles covering a grid
#define RASTER_BYTES (2ull * RASTER_MAX_TILES * 32u + 2ull * RASTER_MAX_TILES)
#define POP_MASK ((1ull << 56) - 1)

// A 32-byte arena slot holds either a node or a leaf (plan 6.1). They share
// the size but not the layout; the kind bitmap says which one a slot is.
typedef struct Node {
    uint32_t child[4];   // nw, ne, sw, se
    uint64_t result;     // low 32: result index (0 = none); high 32: tag
    uint64_t pop_level;  // low 56: population (saturating); high 8: level
} Node;

typedef struct Leaf {
    uint16_t row[16];    // row r, bit x = column x
} Leaf;

_Static_assert(sizeof(Node) == 32, "node slot");
_Static_assert(sizeof(Leaf) == 32, "leaf slot");

// Error and status codes shared with JS.
enum {
    GOL_OK = 0,
    GOL_ERROR_MEMORY = 10,        // arena exhausted even after GC
    GOL_ERROR_TOO_LARGE = 11,     // pattern exceeds coordinate or buffer limits
    GOL_ERROR_FORMAT = 12,        // malformed file
    GOL_ERROR_RULE = 13,          // unsupported rule (detail in last_rule_error)
    GOL_ERROR_ARGUMENT = 14,
    GOL_ERROR_BUSY = 15,
    GOL_ERROR_ABORTED = 16,
};

// A unit of work in a worker's deque (plan 6.1, work stealing). Tasks are
// 64-bit: kind in the top byte, an argument, and the frame index.
enum { TASK_NONE = 0, TASK_RESULT = 1, TASK_EXTRACT = 2, TASK_RASTER = 3, TASK_CONVERT = 4 };
#define TASK_MAKE(kind, arg, frame) (((uint64_t)(kind) << 56) | ((uint64_t)((arg) & 0xffffffu) << 32) | (uint32_t)(frame))
#define TASK_KIND(t) ((uint32_t)((t) >> 56))
#define TASK_ARG(t) ((uint32_t)((t) >> 32) & 0xffffffu)
#define TASK_FRAME(t) ((uint32_t)(t))
#define TASK_FANOUT 0xffffffu   // argument of a flat job's first task: push all tiles

// A continuation frame for the fork-join recursion: it computes the result
// of `node` in two phases (9 subresults, then 4), joined by `pending`.
typedef struct Frame {
    uint32_t node;
    uint32_t parent;     // parent frame index; FRAME_JOB | job for a job root
    uint8_t slot;        // index in the parent's `out`
    uint8_t phase;       // 0: gathering 9, 1: gathering 4
    uint8_t level;
    uint8_t used;
    uint8_t k_full;      // phase 0 computes results (maximal step)
    uint8_t pad[3];
    uint32_t pending;    // atomic join counter
    uint32_t k;          // step exponent for this computation
    uint32_t in[9];      // nodes whose results are needed in this phase
    uint32_t out[9];     // their results
} Frame;
#define FRAME_JOB 0x80000000u

// Chase-Lev deque in shared memory.
typedef struct Deque {
    int64_t top;                 // steal end (atomic)
    int64_t bottom;              // owner end (atomic)
    uint64_t pad[6];
    uint64_t items[DEQUE_CAPACITY];
} Deque;

typedef struct WorkerStats {
    uint64_t tasks, steals, steal_attempts, serial_nodes, kernel_calls, nodes_created, waits;
} WorkerStats;

typedef struct Worker {
    uint32_t id;
    uint32_t alloc_free;         // local free list head (linked via child[0])
    uint32_t alloc_free_count;
    uint32_t alloc_next, alloc_end;  // local bump range
    uint32_t frame_free;         // local frame free list (index), 0 = none
    uint32_t frame_base;         // first frame index owned by this worker
    uint32_t rng;
    uint32_t stack_top;          // address of this worker's stack top
    uint32_t parked;
    uint32_t frame_remote;       // frames freed by other workers (atomic stack)
    uint32_t completed_job;      // job finished by this worker (returned to JS)
    uint32_t pad[4];
    WorkerStats stats;
    Deque deque;
} Worker;

// Jobs submitted by the coordinator (plan 5.2).
enum { JOB_IDLE = 0, JOB_STEP = 1, JOB_EXTRACT = 2, JOB_RASTER = 3, JOB_CONVERT = 4 };
#define MAX_JOBS 4u
typedef struct Job {
    uint32_t kind;
    uint32_t state;      // 0 free, 1 queued, 2 running, 3 done (atomic, waited on)
    uint32_t status;     // GOL_OK or an error
    uint32_t result;     // node result for a step
    uint32_t node;       // input node
    uint32_t level;
    uint32_t k;
    uint32_t pending;    // outstanding tasks for flat jobs (extraction)
    uint32_t args[16];   // flat jobs: arguments; args[15] = task count
} Job;
#define JOB_TASKS 15

// Universe: the current pattern (plan 6.1, bounds). The root covers
// [-2^(level-1), 2^(level-1)) in both axes; the origin never moves.
typedef struct Universe {
    uint32_t root;
    uint32_t level;
    uint64_t generation;
} Universe;

typedef struct Engine {
    uint32_t magic;
    uint32_t abi;
    uint64_t total_bytes;
    uint32_t worker_count;       // compute workers (they park for GC)
    uint32_t threaded;
    // workers[worker_count] is the coordinator's own allocation context: it
    // edits, loads and prepares steps while no job runs.

    // Node arena and hash table.
    uint32_t capacity;           // number of 32-byte slots
    uint32_t table_mask;
    uint32_t bump;               // next never-used slot (atomic)
    uint32_t free_chunks;        // global free chunk list (atomic pop-only during jobs)
    uint32_t gc_threshold;       // slots in use that trigger a GC request
    uint32_t in_use;             // approximate slots handed out (atomic)
    uint32_t gc_count;
    uint32_t last_gc_live;
    uint64_t arena_offset, table_offset, kind_offset, mark_offset;
    uint64_t frames_offset, transfer_offset, scratch_offset, scratch_bytes, view_offset;
    uint64_t stacks_offset, raster_offset;

    uint32_t empty[MAX_LEVEL + 2];   // canonical empty node per level (4..)

    // Rule and caching tags (plan 6.1: variable step size).
    Rule rule;
    KernelRule kernel_rule;
    uint32_t rule_epoch;         // bumped on every rule change
    uint32_t step_k;             // current step exponent
    uint32_t cutoff_level;       // serial below this level
    uint32_t last_rule_error;

    Universe universe;

    // Raster engine (raster.c; the grid comes from the rule): current
    // ping-pong buffer, and the universe root and rule it last matched.
    uint32_t raster_cur, raster_dirty, raster_gens;
    uint32_t raster_root, raster_level, raster_epoch;

    // Roots (plan 6.1, GC): handles with reference counts.
    uint32_t root_node[ROOT_SLOTS];
    uint32_t root_count[ROOT_SLOTS];
    uint32_t root_level[ROOT_SLOTS];

    // Scheduler.
    uint32_t work_signal;        // bumped when work is published (waited on)
    uint32_t idle_workers;
    uint32_t shutdown;
    uint32_t gc_request;         // workers park at the next safe point
    uint32_t gc_parked;
    uint32_t gc_epoch;           // bumped when a parked GC finishes (waited on)
    uint32_t gc_lock;            // guards gc_request, gc_parked and gc_epoch updates
    uint32_t abort_jobs;         // set on a fatal error; tasks drain quickly
    uint32_t coord_lock;         // held by the coordinator while it mutates, or by the GC
    uint32_t inject_lock;
    uint32_t inject_head, inject_tail;
    uint64_t inject[64];
    Job jobs[MAX_JOBS];

    uint32_t stats_gc_ns_lo, stats_gc_ns_hi;
    Worker workers[MAX_WORKERS + 1];
} Engine;

// ---- Engine access -------------------------------------------------------

// Addresses are formed from integer offsets (mem_at), never as
// "null pointer + offset": that is undefined behaviour in C, and the
// optimizer may assume it never happens.
#if GOL_WASM
extern char __heap_base;
GOL_INLINE uint8_t *mem_at(uint64_t offset) { return (uint8_t *)(uintptr_t)offset; }
GOL_INLINE uint64_t mem_offset(const void *p) { return (uint64_t)(uintptr_t)p; }
GOL_INLINE Engine *engine(void) { return (Engine *)(uintptr_t)GOL_ALIGN_UP((uintptr_t)&__heap_base, 64); }
#else
// Native builds (tests, catalog tool) keep the base in one process global.
extern uint8_t *gol_native_base;
GOL_INLINE uint8_t *mem_at(uint64_t offset) { return gol_native_base + offset; }
GOL_INLINE uint64_t mem_offset(const void *p) { return (uint64_t)((const uint8_t *)p - gol_native_base); }
GOL_INLINE Engine *engine(void) { return (Engine *)gol_native_base; }
#endif

GOL_INLINE Node *arena(void) { return (Node *)mem_at(engine()->arena_offset); }
GOL_INLINE Node *node_at(uint32_t i) { return arena() + i; }
GOL_INLINE Leaf *leaf_at(uint32_t i) { return (Leaf *)(arena() + i); }
GOL_INLINE uint32_t *table(void) { return (uint32_t *)mem_at(engine()->table_offset); }
GOL_INLINE uint32_t *kind_bits(void) { return (uint32_t *)mem_at(engine()->kind_offset); }
GOL_INLINE uint32_t *mark_bits(void) { return (uint32_t *)mem_at(engine()->mark_offset); }
GOL_INLINE Frame *frames(void) { return (Frame *)mem_at(engine()->frames_offset); }
GOL_INLINE uint8_t *transfer(void) { return mem_at(engine()->transfer_offset); }
GOL_INLINE uint8_t *scratch(void) { return mem_at(engine()->scratch_offset); }
GOL_INLINE uint8_t *view_buffer(uint32_t i) { return mem_at(engine()->view_offset + (uint64_t)i * VIEW_BYTES); }

GOL_INLINE uint32_t node_level(uint32_t i) { return (uint32_t)(node_at(i)->pop_level >> 56); }
GOL_INLINE bool is_leaf(uint32_t i) { return (ATOMIC_LOAD_RELAXED(&kind_bits()[i >> 5]) >> (i & 31)) & 1; }

// ---- arena.c --------------------------------------------------------------
uint64_t arena_layout_bytes(uint64_t total_bytes, uint32_t workers);
int arena_init(uint64_t total_bytes, uint32_t workers, uint32_t threaded);

// ---- hashlife.c -----------------------------------------------------------
void hl_init_empties(Worker *w);
uint32_t hl_alloc(Worker *w);
void hl_free_slot(Worker *w, uint32_t i);
uint32_t hl_leaf(Worker *w, const uint16_t rows[16]);
uint32_t hl_node(Worker *w, uint32_t nw, uint32_t ne, uint32_t sw, uint32_t se, uint32_t level);
uint32_t hl_empty(uint32_t level);
uint64_t hl_population(uint32_t i, uint32_t level);
uint32_t hl_leaf_population(uint32_t i);
uint32_t hl_cached_result(uint32_t i, uint32_t level, uint32_t k);
void hl_store_result(uint32_t i, uint32_t level, uint32_t k, uint32_t result);
uint32_t hl_base_case(Worker *w, uint32_t node, uint32_t k);
uint32_t hl_result_serial(Worker *w, uint32_t node, uint32_t level, uint32_t k);
void hl_nine(Worker *w, uint32_t node, uint32_t level, uint32_t k, uint32_t out[9], bool *need_compute);
uint32_t hl_four(Worker *w, const uint32_t r[9], uint32_t level, uint32_t out[4]);
uint32_t hl_join(Worker *w, const uint32_t r[4], uint32_t level);
uint32_t hl_centre(Worker *w, uint32_t node, uint32_t level);
bool hl_memory_failed(void);
void hl_set_rule(const Rule *rule);
int hl_gc(Worker *w);
bool hl_gc_wanted(void);

// Universe helpers.
uint32_t hl_expand(Worker *w, uint32_t root, uint32_t level);
bool hl_centred(uint32_t root, uint32_t level);
void hl_shrink(Worker *w, Universe *u);
int hl_get_cell(uint32_t root, uint32_t level, int64_t x, int64_t y);
uint32_t hl_set_cell(Worker *w, uint32_t root, uint32_t level, int64_t x, int64_t y, int value);
bool hl_bounds(uint32_t root, uint32_t level, int64_t *x0, int64_t *y0, int64_t *x1, int64_t *y1);
int hl_universe_fit(Worker *w, Universe *u, int64_t x0, int64_t y0, int64_t x1, int64_t y1);
uint32_t hl_or(Worker *w, uint32_t a, uint32_t b, uint32_t level);

// Roots.
uint32_t root_acquire(uint32_t node);
uint32_t root_acquire_level(uint32_t node, uint32_t level);
void root_release(uint32_t handle);

// ---- sched.c --------------------------------------------------------------
int sched_step(Worker *w, uint32_t k);
uint32_t sched_worker_run(uint32_t id);
uint32_t sched_submit_result(uint32_t node, uint32_t level, uint32_t k);
uint32_t sched_submit_flat(uint32_t kind, uint32_t tasks, const uint32_t *args, uint32_t arg_count);
void sched_run_inline(uint32_t job);
void sched_mark_frames(void);
void sched_complete_flat_task(Worker *w, uint32_t job);
void sched_release_job(uint32_t job);
GOL_INLINE Worker *coordinator(void) { return &engine()->workers[engine()->worker_count]; }

// The coordinator and the GC exclude each other: the coordinator holds the
// lock while it creates nodes or frames, and the GC runs only under it.
GOL_INLINE void coord_enter(void) {
    uint32_t *l = &engine()->coord_lock, expected = 0;
    while (!ATOMIC_CAS(l, &expected, 1u)) { gol_wait32(l, expected); expected = 0; }
}
GOL_INLINE void coord_leave(void) {
    ATOMIC_STORE(&engine()->coord_lock, 0u);
    gol_notify_all(&engine()->coord_lock);
}

// ---- render.c ---------------------------------------------------------------
void extract_task(Worker *w, uint32_t job, uint32_t tile);
uint32_t extract_submit(uint32_t root, uint32_t level, uint32_t z, int64_t sx0, int64_t sy0,
    uint32_t width, uint32_t height, uint32_t out_offset);
uint32_t extract_prepare_root(uint32_t root, uint32_t level, uint32_t z, uint32_t *out_level);
void sched_mark_jobs(void);
// GC marking entry point for the scheduler's roots (hashlife.c).
void gc_mark(uint32_t node, uint32_t level);

// ---- formats.c ------------------------------------------------------------------
enum { FORMAT_AUTO = 0, FORMAT_RLE = 1, FORMAT_MC = 2, FORMAT_LIFE105 = 3, FORMAT_LIFE106 = 4, FORMAT_CELLS = 5 };
int load_begin(uint32_t format);
int load_feed(uint32_t length);
int load_end(void);
int load_commit(void);
void load_cancel(void);
uint32_t load_root(void);
uint32_t load_root_level(void);
const char *load_comment(uint32_t *length);
const Rule *load_rule(void);
uint32_t load_format(void);
int save_pattern(uint32_t format, uint32_t root, uint32_t level, uint64_t generation);
// Row visitors are dispatched with a switch, not function pointers: the XCC
// linker cannot relocate clang's indirect-call tables.
enum { RUN_RLE = 1, RUN_CELLS = 2, RUN_LIFE106 = 3, RUN_MOVE = 4, RUN_LIST = 5 };
int for_each_row(uint32_t root, uint32_t level, int64_t x0, int64_t y0, int64_t x1, int64_t y1, int sink, void *ctx);
void edit_move_run(int64_t x, int64_t y, uint64_t length, void *ctx);
void edit_list_run(int64_t x, int64_t y, uint64_t length, void *ctx);
void load_set_offset(int64_t dx, int64_t dy);
void load_run(int64_t x, int64_t y, uint64_t count);
void load_cell(int64_t x, int64_t y);
int load_status(void);
uint32_t load_handle(void);
#if !GOL_WASM
extern void (*gol_native_write)(const uint8_t *data, uint32_t length);
#endif

// ---- step.c -------------------------------------------------------------------
int step_begin(uint32_t k, uint32_t *job);
int step_finish(uint32_t job);
int step_run_inline(uint32_t k);
int engine_collect(void);

#endif
