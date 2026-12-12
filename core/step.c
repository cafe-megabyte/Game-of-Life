// Stepping the universe by 2^k generations (plan 6.1, bounds) and the
// coordinator's GC between jobs.
#include "engine.h"

// Pads the universe until everything alive lies in the centre quarter and
// the level is at least k + 2, then pads once more: the result of that root
// (one level smaller, centred) is the universe after 2^k generations, and
// nothing can have escaped it.
static int step_begin_locked(uint32_t k, uint32_t *job);

int step_begin(uint32_t k, uint32_t *job) {
    coord_enter();
    int status = step_begin_locked(k, job);
    coord_leave();
    return status;
}

static int step_begin_locked(uint32_t k, uint32_t *job) {
    Engine *e = engine();
    if (k > MAX_STEP_LOG2) return GOL_ERROR_ARGUMENT;
    Worker *c = coordinator();
    Universe *u = &e->universe;
    Universe saved = *u;
    while (u->level < k + 2 || u->level < 6 || !hl_centred(u->root, u->level)) {
        if (u->level >= MAX_LEVEL - 1) { *u = saved; return GOL_ERROR_TOO_LARGE; }
        u->root = hl_expand(c, u->root, u->level);
        ++u->level;
    }
    uint32_t padded = hl_expand(c, u->root, u->level);
    // An allocation failure yields wrong nodes: keep the old universe.
    if (hl_memory_failed()) { *u = saved; return GOL_ERROR_MEMORY; }
    e->step_k = k;
    *job = sched_submit_result(padded, u->level + 1, k);
    return *job == 0xffffffffu ? GOL_ERROR_BUSY : GOL_OK;
}

int step_finish(uint32_t job) {
    Engine *e = engine();
    coord_enter();
    Job *j = &e->jobs[job];
    int status = (int)j->status;
    if (!status && hl_memory_failed()) status = GOL_ERROR_MEMORY;
    if (!status) {
        Universe *u = &e->universe;
        u->root = j->result;
        // u->level is unchanged: the result of the padded root (level + 1)
        // has the universe's level again.
        u->generation += (uint64_t)1 << j->k;
        hl_shrink(coordinator(), u);
    }
    sched_release_job(job);
    coord_leave();
    return status;
}

// Collects garbage between jobs (no task in flight) and clears a memory
// failure so the next job can run.
int engine_collect(void) {
    Engine *e = engine();
    coord_enter();
    int status = hl_gc(coordinator());
    ATOMIC_STORE(&e->abort_jobs, 0u);
    coord_leave();
    return status;
}

// Single-worker stepping (no threads, native tests): retries once after a
// collection when the arena runs out.
int step_run_inline(uint32_t k) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        uint32_t job;
        int status = step_begin(k, &job);
        if (status == GOL_OK) {
            sched_run_inline(job);
            status = step_finish(job);
        }
        if (status != GOL_ERROR_MEMORY) return status;
        if (engine_collect() != GOL_OK) return GOL_ERROR_MEMORY;
    }
    return GOL_ERROR_MEMORY;
}
