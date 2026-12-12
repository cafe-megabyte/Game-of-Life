// Static partitioning of the shared memory (plan 5.1: no malloc in the core).
//
// Layout, from the engine block upwards (all 64-byte aligned):
//
//   Engine | worker stacks | frames | transfer buffer | 2 view buffers | raster |
//   scratch |
//   hash table (2^table_log2 u32) | kind bitmap | mark bitmap | node arena
//
// The node arena holds 2^(table_log2 - 1) slots, so the table is always at
// least twice the arena's capacity and never resizes while workers run.
#include "engine.h"

typedef struct Layout {
    uint64_t stacks, frames, transfer, view, raster, scratch, scratch_bytes, table, kind, mark, arena, end;
    uint32_t capacity;
} Layout;

static uint64_t scratch_size(uint32_t table_log2) {
    // About 1/8 of the arena, between 4 MiB and 256 MiB.
    uint64_t arena_bytes = ((uint64_t)1 << (table_log2 - 1)) * 32;
    uint64_t s = arena_bytes / 8;
    if (s < (4u << 20)) s = 4u << 20;
    if (s > (256u << 20)) s = 256u << 20;
    return s;
}

static Layout layout(uint64_t engine_offset, uint32_t table_log2, uint32_t workers) {
    Layout l;
    uint64_t at = GOL_ALIGN_UP(engine_offset + sizeof(Engine), 64);
    l.stacks = at;
    at += GOL_WASM ? (uint64_t)(workers + 1) * WORKER_STACK_BYTES : 0;
    at = GOL_ALIGN_UP(at, 64);
    l.frames = at;
    at += (uint64_t)(workers + 1) * FRAMES_PER_WORKER * sizeof(Frame) + sizeof(Frame);
    at = GOL_ALIGN_UP(at, 64);
    l.transfer = at;
    at += TRANSFER_BYTES;
    l.view = at;
    at += 2ull * VIEW_BYTES;
    l.raster = at;
    at = GOL_ALIGN_UP(at + RASTER_BYTES, 64);
    l.scratch = at;
    l.scratch_bytes = scratch_size(table_log2);
    at += l.scratch_bytes;
    l.table = at;
    at += ((uint64_t)1 << table_log2) * 4;
    l.capacity = (uint32_t)((uint64_t)1 << (table_log2 - 1));
    l.kind = at;
    at += GOL_ALIGN_UP(l.capacity / 8, 64);
    l.mark = at;
    at += GOL_ALIGN_UP(l.capacity / 8, 64);
    l.arena = GOL_ALIGN_UP(at, 64);
    l.end = l.arena + (uint64_t)l.capacity * 32;
    return l;
}

static uint64_t engine_offset(void) { return mem_offset(engine()); }

// Total bytes of memory (from address 0 in WASM) needed for a given table.
EXPORT(layout_bytes) uint64_t layout_bytes(uint32_t table_log2, uint32_t workers) {
    if (table_log2 < 12 || table_log2 > 30 || workers < 1 || workers > MAX_WORKERS) return 0;
    return layout(engine_offset(), table_log2, workers).end;
}

int arena_init(uint64_t table_log2, uint32_t workers, uint32_t threaded) {
    if (table_log2 < 12 || table_log2 > 30 || workers < 1 || workers > MAX_WORKERS) return GOL_ERROR_ARGUMENT;
    Engine *e = engine();
    Layout l = layout(engine_offset(), (uint32_t)table_log2, workers);
    gol_memset(e, 0, sizeof *e);
    e->magic = 0x4c494645u;  // "LIFE"
    e->abi = GOL_ABI_VERSION;
    e->total_bytes = l.end;
    e->worker_count = workers;
    e->threaded = threaded;
    e->capacity = l.capacity;
    e->table_mask = ((uint32_t)1 << table_log2) - 1;
    e->stacks_offset = l.stacks;
    e->frames_offset = l.frames;
    e->transfer_offset = l.transfer;
    e->view_offset = l.view;
    e->raster_offset = l.raster;
    e->scratch_offset = l.scratch;
    e->scratch_bytes = l.scratch_bytes;
    e->table_offset = l.table;
    e->kind_offset = l.kind;
    e->mark_offset = l.mark;
    e->arena_offset = l.arena;
    e->bump = 1;  // slot 0 is the null index
    e->gc_threshold = (uint32_t)((uint64_t)l.capacity * 3 / 4);
    e->rule = rule_life();
    kernel_rule_init(&e->kernel_rule, &e->rule);
    e->rule_epoch = 1;
    e->cutoff_level = 10;
    gol_memset(table(), 0, ((uint64_t)1 << table_log2) * 4);
    gol_memset(kind_bits(), 0, l.capacity / 8);
    gol_memset(mark_bits(), 0, l.capacity / 8);
    gol_memset(frames(), 0, (uint64_t)(workers + 1) * FRAMES_PER_WORKER * sizeof(Frame) + sizeof(Frame));
    for (uint32_t i = 0; i <= workers; ++i) {
        Worker *w = &e->workers[i];
        w->id = i;
        w->rng = 0x9e3779b9u * (i + 1);
        // Frame 0 is the null frame; worker i owns [1 + i*F, 1 + (i+1)*F).
        w->frame_base = 1 + i * FRAMES_PER_WORKER;
        for (uint32_t f = 0; f < FRAMES_PER_WORKER; ++f) {
            Frame *fr = &frames()[w->frame_base + f];
            fr->parent = f + 1 < FRAMES_PER_WORKER ? w->frame_base + f + 1 : 0;  // free list link
        }
        w->frame_free = w->frame_base;
        w->stack_top = (uint32_t)(l.stacks + (uint64_t)(i + 1) * WORKER_STACK_BYTES);
    }
    hl_init_empties(&e->workers[workers]);
    e->universe.level = 6;
    e->universe.root = hl_empty(6);
    e->universe.generation = 0;
    return GOL_OK;
}
