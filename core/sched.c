// Work-stealing scheduler (plan 6.1, parallelism).
//
// Every compute worker owns a Chase-Lev deque in shared memory. The Hashlife
// recursion runs as fork-join in continuation-passing style: a frame gathers
// the 9 (then 4) subresults of one node through an atomic join counter, and
// whichever worker delivers the last subresult continues the frame. Nobody
// blocks while waiting for subresults. Idle workers steal the oldest (and so
// largest) task of a random victim and otherwise sleep on a futex word.
//
// Below the cutoff level a task is computed serially on the worker's stack.
// Two workers may compute the same node at the same time: results are
// idempotent caches, so that is correct.
//
// GC safe points sit between tasks. When the arena passes the threshold, the
// workers park; the last one to park collects (frames are roots) and wakes
// the others.
#include "engine.h"

// ---- Deque ---------------------------------------------------------------------

static bool deque_push(Deque *d, uint64_t task) {
    int64_t b = ATOMIC_LOAD_RELAXED(&d->bottom), t = ATOMIC_LOAD(&d->top);
    if (b - t >= (int64_t)DEQUE_CAPACITY) return false;
    __atomic_store_n(&d->items[b & (DEQUE_CAPACITY - 1)], task, __ATOMIC_RELAXED);
    ATOMIC_STORE(&d->bottom, b + 1);
    return true;
}

static uint64_t deque_pop(Deque *d) {
    int64_t b = ATOMIC_LOAD_RELAXED(&d->bottom) - 1;
    __atomic_store_n(&d->bottom, b, __ATOMIC_SEQ_CST);
    ATOMIC_FENCE();
    int64_t t = __atomic_load_n(&d->top, __ATOMIC_SEQ_CST);
    if (t > b) { __atomic_store_n(&d->bottom, b + 1, __ATOMIC_RELAXED); return 0; }
    uint64_t task = __atomic_load_n(&d->items[b & (DEQUE_CAPACITY - 1)], __ATOMIC_RELAXED);
    if (t == b) {
        if (!ATOMIC_CAS(&d->top, &t, t + 1)) task = 0;
        __atomic_store_n(&d->bottom, b + 1, __ATOMIC_RELAXED);
    }
    return task;
}

static uint64_t deque_steal(Deque *d) {
    int64_t t = __atomic_load_n(&d->top, __ATOMIC_SEQ_CST);
    ATOMIC_FENCE();
    int64_t b = __atomic_load_n(&d->bottom, __ATOMIC_SEQ_CST);
    if (t >= b) return 0;
    uint64_t task = __atomic_load_n(&d->items[t & (DEQUE_CAPACITY - 1)], __ATOMIC_RELAXED);
    if (!ATOMIC_CAS(&d->top, &t, t + 1)) return 0;
    return task;
}

// ---- Wake-ups ------------------------------------------------------------------------

static void wake_workers(void) {
    Engine *e = engine();
    if (ATOMIC_LOAD(&e->idle_workers)) {
        ATOMIC_ADD(&e->work_signal, 1u);
        gol_notify_all(&e->work_signal);
    }
}

static void execute(Worker *w, uint64_t task);

static void push_task(Worker *w, uint64_t task) {
    // A full deque (or the coordinator, which has no thieves) runs the task now.
    if (w->id >= engine()->worker_count || !deque_push(&w->deque, task)) { execute(w, task); return; }
    wake_workers();
}

// ---- Frames --------------------------------------------------------------------------

static uint32_t frame_owner(uint32_t f) { return (f - 1) / FRAMES_PER_WORKER; }

static uint32_t frame_alloc(Worker *w) {
    if (!w->frame_free) w->frame_free = ATOMIC_EXCHANGE(&w->frame_remote, 0u);
    uint32_t f = w->frame_free;
    if (!f) return 0;
    w->frame_free = frames()[f].parent;
    frames()[f].used = 1;
    return f;
}

static void frame_free(Worker *w, uint32_t f) {
    Frame *fr = &frames()[f];
    fr->used = 0;
    uint32_t owner = frame_owner(f);
    if (owner == w->id) { fr->parent = w->frame_free; w->frame_free = f; return; }
    Worker *o = &engine()->workers[owner];
    uint32_t head = ATOMIC_LOAD(&o->frame_remote);
    do { fr->parent = head; } while (!ATOMIC_CAS(&o->frame_remote, &head, f));
}

void sched_mark_frames(void) {
    Engine *e = engine();
    uint32_t total = (e->worker_count + 1) * FRAMES_PER_WORKER;
    for (uint32_t f = 1; f <= total; ++f) {
        Frame *fr = &frames()[f];
        if (!fr->used) continue;
        if (fr->node) gc_mark(fr->node, fr->level);
        // At a safe point, inputs are always one level down and outputs two
        // levels down (the job sentinel's level is its node's level + 1).
        for (uint32_t i = 0; i < 9; ++i) {
            if (fr->in[i]) gc_mark(fr->in[i], fr->level - 1u);
            if (fr->out[i]) gc_mark(fr->out[i], fr->level - 2u);
        }
    }
}

// ---- Jobs ----------------------------------------------------------------------------

// Running extraction jobs keep their root alive (the renderer's root). A
// finished step job keeps its result alive until the coordinator takes it:
// a GC between job_finish and step_finish must not free the new root.
void sched_mark_jobs(void) {
    Engine *e = engine();
    for (uint32_t i = 0; i < MAX_JOBS; ++i) {
        Job *j = &e->jobs[i];
        uint32_t state = ATOMIC_LOAD(&j->state);
        if (state == 2u && j->kind == JOB_EXTRACT && j->args[0]) gc_mark(j->args[0], j->args[1]);
        if (state == 3u && j->kind == JOB_STEP && j->result && !j->status) gc_mark(j->result, j->level - 1);
    }
}

static void job_finish(Worker *w, uint32_t job, uint32_t status) {
    Job *j = &engine()->jobs[job];
    if (status) j->status = status;
    if (hl_memory_failed() && !j->status) j->status = GOL_ERROR_MEMORY;
    ATOMIC_STORE(&j->state, 3u);
    gol_notify_all(&j->state);
    w->completed_job = job + 1;
}

static void deliver(Worker *w, uint32_t f, uint32_t slot, uint32_t result);

// Schedules the children f->in[0..count) whose results are not cached yet.
// A guard count keeps the frame alive until all children are pushed.
static void spawn(Worker *w, uint32_t f, uint32_t count) {
    Frame *fr = &frames()[f];
    uint32_t level = fr->level - 1;
    ATOMIC_STORE(&fr->pending, count + 1);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t cached = hl_cached_result(fr->in[i], level, fr->k);
        if (!cached && !(node_at(fr->in[i])->pop_level & POP_MASK)) cached = hl_empty(level - 1);
        if (cached) { fr->out[i] = cached; ATOMIC_SUB(&fr->pending, 1u); }
        else push_task(w, TASK_MAKE(TASK_RESULT, i, f));
    }
    // Drop the guard; if every child already delivered, continue here.
    if (ATOMIC_SUB(&fr->pending, 1u) == 1) deliver(w, f, 0xff, 0);
}

// Runs the continuation of frame f once its phase is complete, then walks
// up through every parent whose phase this completes.
static void deliver(Worker *w, uint32_t f, uint32_t slot, uint32_t result) {
    for (;;) {
        Frame *fr = &frames()[f];
        if (slot != 0xff) {
            fr->out[slot] = result;
            if (ATOMIC_SUB(&fr->pending, 1u) != 1) return;
        }
        // Phase complete.
        if (fr->phase == 2) {  // job sentinel
            Job *j = &engine()->jobs[fr->parent & ~FRAME_JOB];
            j->result = fr->out[0];
            uint32_t job = fr->parent & ~FRAME_JOB;
            frame_free(w, f);
            job_finish(w, job, GOL_OK);
            return;
        }
        if (fr->phase == 0) {
            uint32_t four[4];
            hl_four(w, fr->out, fr->level, four);
            fr->phase = 1;
            for (int i = 0; i < 4; ++i) { fr->in[i] = four[i]; fr->out[i] = 0; }
            for (int i = 4; i < 9; ++i) fr->in[i] = fr->out[i] = 0;
            spawn(w, f, 4);
            return;
        }
        // Phase 1: join and pass the result up.
        uint32_t r = hl_join(w, fr->out, fr->level);
        hl_store_result(fr->node, fr->level, fr->k, r);
        uint32_t parent = fr->parent, up = fr->slot;
        frame_free(w, f);
        f = parent; slot = up; result = r;
    }
}

static void run_result(Worker *w, uint32_t f, uint32_t slot) {
    Engine *e = engine();
    Frame *parent = &frames()[f];
    uint32_t node = parent->in[slot], level = parent->level - 1, k = parent->k;
    uint32_t r = hl_cached_result(node, level, k);
    if (!r && !(node_at(node)->pop_level & POP_MASK)) r = hl_empty(level - 1);
    if (!r && (level <= e->cutoff_level || hl_memory_failed())) r = hl_result_serial(w, node, level, k);
    if (r) { deliver(w, f, slot, r); return; }
    uint32_t g = frame_alloc(w);
    if (!g) { deliver(w, f, slot, hl_result_serial(w, node, level, k)); return; }
    Frame *fr = &frames()[g];
    fr->node = node; fr->parent = f; fr->slot = (uint8_t)slot; fr->level = (uint8_t)level;
    fr->k = k; fr->phase = 0;
    bool compute;
    hl_nine(w, node, level, k, fr->in, &compute);
    fr->k_full = compute;
    for (int i = 0; i < 9; ++i) fr->out[i] = 0;
    if (compute) spawn(w, g, 9);
    else {
        for (int i = 0; i < 9; ++i) fr->out[i] = fr->in[i];
        deliver(w, g, 0xff, 0);
    }
}

static void execute(Worker *w, uint64_t task) {
    ++w->stats.tasks;
    uint32_t kind = TASK_KIND(task), arg = TASK_ARG(task), frame = TASK_FRAME(task);
    if ((kind == TASK_EXTRACT || kind == TASK_RASTER) && arg == TASK_FANOUT) {
        // A flat job arrives as one injected task: push every tile (thieves
        // spread them), in reverse so the owner starts with tile 0.
        uint32_t count = engine()->jobs[frame].args[JOB_TASKS];
        for (uint32_t i = count; i-- > 0;) push_task(w, TASK_MAKE(kind, i, frame));
        return;
    }
    switch (kind) {
    case TASK_RESULT: run_result(w, frame, arg); break;
    case TASK_EXTRACT: extract_task(w, frame, arg); break;
    default: break;
    }
}

void sched_complete_flat_task(Worker *w, uint32_t job) {
    Job *j = &engine()->jobs[job];
    if (ATOMIC_SUB(&j->pending, 1u) == 1) job_finish(w, job, GOL_OK);
}

// ---- Injection queue (coordinator -> workers) -----------------------------------------

static void lock(uint32_t *l) {
    uint32_t expected = 0;
    while (!ATOMIC_CAS(l, &expected, 1u)) { expected = 0; gol_pause(); }
}
static void unlock(uint32_t *l) { ATOMIC_STORE(l, 0u); }

static void inject(uint64_t task) {
    Engine *e = engine();
    lock(&e->inject_lock);
    e->inject[e->inject_tail % 64] = task;
    ATOMIC_STORE(&e->inject_tail, e->inject_tail + 1);
    unlock(&e->inject_lock);
    ATOMIC_ADD(&e->work_signal, 1u);
    gol_notify_all(&e->work_signal);
}

static uint64_t take_injected(void) {
    Engine *e = engine();
    if (ATOMIC_LOAD(&e->inject_head) == ATOMIC_LOAD(&e->inject_tail)) return 0;
    lock(&e->inject_lock);
    uint64_t task = 0;
    if (e->inject_head != ATOMIC_LOAD(&e->inject_tail)) {
        task = e->inject[e->inject_head % 64];
        ATOMIC_STORE(&e->inject_head, e->inject_head + 1);
    }
    unlock(&e->inject_lock);
    return task;
}

static uint32_t job_alloc(uint32_t kind) {
    Engine *e = engine();
    for (uint32_t i = 0; i < MAX_JOBS; ++i) {
        uint32_t expected = 0;
        if (ATOMIC_CAS(&e->jobs[i].state, &expected, 1u)) {
            Job *j = &e->jobs[i];
            j->kind = kind; j->status = GOL_OK; j->result = 0; j->pending = 0;
            return i;
        }
    }
    return 0xffffffffu;
}

void sched_release_job(uint32_t job) {
    if (job < MAX_JOBS) ATOMIC_STORE(&engine()->jobs[job].state, 0u);
}

// Submits "compute the result of `node` (at `level`) with step 2^k".
uint32_t sched_submit_result(uint32_t node, uint32_t level, uint32_t k) {
    Engine *e = engine();
    uint32_t job = job_alloc(JOB_STEP);
    if (job == 0xffffffffu) return job;
    Worker *c = coordinator();
    uint32_t f = frame_alloc(c);
    Frame *fr = &frames()[f];
    fr->node = 0; fr->parent = FRAME_JOB | job; fr->slot = 0; fr->phase = 2;
    fr->level = (uint8_t)(level + 1); fr->k = k; fr->k_full = 1;
    for (int i = 0; i < 9; ++i) fr->in[i] = fr->out[i] = 0;
    fr->in[0] = node;
    ATOMIC_STORE(&fr->pending, 1u);
    e->jobs[job].node = node; e->jobs[job].level = level; e->jobs[job].k = k;
    ATOMIC_STORE(&e->jobs[job].state, 2u);
    inject(TASK_MAKE(TASK_RESULT, 0, f));
    return job;
}

// Submits a job of `tasks` independent tasks (viewport extraction, raster).
uint32_t sched_submit_flat(uint32_t kind, uint32_t tasks, const uint32_t *args, uint32_t arg_count) {
    Engine *e = engine();
    uint32_t job = job_alloc(kind);
    if (job == 0xffffffffu) return job;
    Job *j = &e->jobs[job];
    for (uint32_t i = 0; i < arg_count && i < JOB_TASKS; ++i) j->args[i] = args[i];
    j->args[JOB_TASKS] = tasks;
    if (!tasks) { ATOMIC_STORE(&j->state, 3u); return job; }
    ATOMIC_STORE(&j->pending, tasks);
    ATOMIC_STORE(&j->state, 2u);
    uint32_t task_kind = kind == JOB_EXTRACT ? TASK_EXTRACT : TASK_RASTER;
    inject(TASK_MAKE(task_kind, TASK_FANOUT, job));
    return job;
}

// ---- Worker loop -----------------------------------------------------------------------

static void lock(uint32_t *l);
static void unlock(uint32_t *l);

// Parks this worker if a GC is requested; the last worker to park runs it.
// Requesting, parking and finishing happen under gc_lock, so a worker can
// only count itself for the cycle that is actually in progress (a stale
// count would let the next GC start while a worker still runs a task).
static bool safe_point(Worker *w) {
    Engine *e = engine();
    if (!ATOMIC_LOAD(&e->gc_request) && !hl_gc_wanted()) return false;
    lock(&e->gc_lock);
    if (!e->gc_request) {
        if (!hl_gc_wanted()) { unlock(&e->gc_lock); return false; }
        ATOMIC_STORE(&e->gc_request, 1u);
        ATOMIC_ADD(&e->work_signal, 1u);
        gol_notify_all(&e->work_signal);
    }
    uint32_t epoch = e->gc_epoch;
    bool last = ++e->gc_parked == e->worker_count;
    unlock(&e->gc_lock);
    if (last) {
        // Everyone else is between tasks. Wait for the coordinator to leave
        // any section that holds raw node indices.
        coord_enter();
        if (hl_gc(w) != GOL_OK) ATOMIC_OR(&e->abort_jobs, 1u);
        coord_leave();
        lock(&e->gc_lock);
        e->gc_parked = 0;
        ATOMIC_STORE(&e->gc_request, 0u);
        ATOMIC_STORE(&e->gc_epoch, epoch + 1);
        unlock(&e->gc_lock);
        gol_notify_all(&e->gc_epoch);
    } else {
        while (ATOMIC_LOAD(&e->gc_epoch) == epoch) gol_wait32(&e->gc_epoch, epoch);
    }
    return true;
}

static uint64_t find_work(Worker *w) {
    Engine *e = engine();
    uint64_t task = deque_pop(&w->deque);
    if (task) return task;
    task = take_injected();
    if (task) return task;
    uint32_t n = e->worker_count;
    if (n > 1) {
        for (uint32_t attempt = 0; attempt < 2 * n; ++attempt) {
            w->rng = w->rng * 1664525u + 1013904223u;
            uint32_t victim = (w->rng >> 8) % n;
            if (victim == w->id) continue;
            ++w->stats.steal_attempts;
            task = deque_steal(&e->workers[victim].deque);
            if (task) { ++w->stats.steals; return task; }
        }
    }
    return 0;
}

// Runs tasks until this worker finishes a job (returns job + 1) or the engine
// shuts down (returns 0). JS posts a message for every finished job and then
// calls this again.
uint32_t sched_worker_run(uint32_t id) {
    Engine *e = engine();
    if (id >= e->worker_count) return 0;
    Worker *w = &e->workers[id];
    w->completed_job = 0;
    for (;;) {
        if (ATOMIC_LOAD(&e->shutdown)) return 0;
        safe_point(w);
        uint64_t task = find_work(w);
        if (task) {
            execute(w, task);
            if (w->completed_job) { uint32_t j = w->completed_job; w->completed_job = 0; return j; }
            continue;
        }
        // Idle: announce, re-check, then sleep until work is published.
        uint32_t signal = ATOMIC_LOAD(&e->work_signal);
        ATOMIC_ADD(&e->idle_workers, 1u);
        task = find_work(w);
        if (!task && !ATOMIC_LOAD(&e->gc_request) && !ATOMIC_LOAD(&e->shutdown)) {
            ++w->stats.waits;
            gol_wait32(&e->work_signal, signal);
        }
        ATOMIC_SUB(&e->idle_workers, 1u);
        if (task) {
            execute(w, task);
            if (w->completed_job) { uint32_t j = w->completed_job; w->completed_job = 0; return j; }
        }
    }
}

// Single-worker execution (no SharedArrayBuffer, and native tests): runs
// worker 0's loop on the calling thread until `job` is done.
void sched_run_inline(uint32_t job) {
    Engine *e = engine();
    Worker *w = &e->workers[0];
    Job *j = &e->jobs[job];
    while (ATOMIC_LOAD(&j->state) != 3u) {
        safe_point(w);
        uint64_t task = find_work(w);
        if (!task) break;  // nothing left: the job cannot progress
        w->completed_job = 0;
        execute(w, task);
    }
    w->completed_job = 0;
}
