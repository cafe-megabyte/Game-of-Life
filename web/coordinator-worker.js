// Coordinator worker (plan 5.2): serves the engine API, owns the scheduler's
// job submissions and the GC safe points between jobs, and does not compute
// itself when compute workers exist. Without cross-origin isolation it runs
// the single-threaded SIMD module and computes inline (plan 5.1 fallback).
import {createHistory} from './history.js';
import {megaRegion} from './mega-region.js';

const BASE = new URL('./', import.meta.url);
// LOCKED (16) is the app's own: an action that megacells do not allow.
const ERROR = {OK: 0, MEMORY: 10, TOO_LARGE: 11, FORMAT: 12, RULE: 13, ARGUMENT: 14, BUSY: 15, LOCKED: 16};
const FORMATS = {auto: 0, rle: 1, mc: 2, life105: 3, life106: 4, cells: 5};

let ex, memory, threaded = false, workerCount = 1, computeWorkers = [];
let transferAddress = 0, viewCapacity = 0;
let renderPort = null;
let saveChunks = null;
const jobWaiters = new Map(), finishedJobs = new Set();

// ---- Engine bootstrap -----------------------------------------------------------

function heapView() { return new Uint8Array(memory.buffer); }
function transfer(length) { return new Uint8Array(memory.buffer, transferAddress, length); }
function writeText(text) {
  const bytes = new TextEncoder().encode(text);
  transfer(bytes.length).set(bytes);
  return bytes.length;
}
function readText(length) { return new TextDecoder().decode(transfer(length).slice()); }

const imports = () => ({env: {
  memory,
  host_write(pointer, length) { saveChunks?.push(new Uint8Array(memory.buffer, pointer, length).slice()); },
}});

async function boot({isolated, budgetBytes, hardwareConcurrency}) {
  threaded = isolated && self.crossOriginIsolated !== false && typeof SharedArrayBuffer === 'function';
  if (threaded) {
    try { await bootThreaded(budgetBytes, hardwareConcurrency); }
    catch (error) {
      // WebKit sometimes refuses shared memory or threads after many reloads
      // in one tab process ("Out of memory"); the single-threaded engine
      // still starts, and the shell shows the fallback notice.
      console.warn('Game of Life: threaded engine failed, using one thread:', error);
      for (const worker of computeWorkers.splice(0)) worker.terminate();
      threaded = false;
    }
  }
  if (!threaded) await bootSingle(budgetBytes);
  transferAddress = ex.transfer_address();
  viewCapacity = ex.view_capacity();
  history.reset();
  return {threaded, workers: threaded ? workerCount : 0, capacity: ex.memory_capacity(),
    bytes: memory.buffer.byteLength, memory: threaded ? memory : null};
}

async function bootThreaded(budgetBytes, hardwareConcurrency) {
  const module = await WebAssembly.compileStreaming(fetch(new URL('engine-simd-threads.wasm', BASE)));
  workerCount = Math.max(1, Math.min(64, (hardwareConcurrency || 4) - 2));
  // Probe the layout with a small memory, then allocate the real one,
  // halving the budget until the browser grants it (plan 5.1).
  const probe = new WebAssembly.Memory({initial: 64, maximum: 64, shared: true});
  const probeEx = new WebAssembly.Instance(module, {env: {memory: probe, host_write() {}}}).exports;
  let budget = budgetBytes, log2 = 0;
  for (;;) {
    log2 = 0;
    for (let l = 12; l <= 30; ++l) if (Number(probeEx.layout_bytes(l, workerCount)) <= budget) log2 = l;
    const pages = Math.ceil(Number(probeEx.layout_bytes(log2, workerCount)) / 65536);
    // No table size fits: the browser has no memory left for us (WebKit
    // after many reloads in one tab process). Not an argument error.
    if (!log2) throw new EngineError(ERROR.MEMORY, 'browser');
    try { memory = new WebAssembly.Memory({initial: pages, maximum: pages, shared: true}); break; }
    catch { if (budget <= 64 << 20) throw new EngineError(ERROR.MEMORY, 'browser'); budget /= 2; }
  }
  ex = new WebAssembly.Instance(module, imports()).exports;
  ex.init_memory();
  // engine_init runs on the module's default stack; afterwards the
  // coordinator uses its own stack region like every worker.
  check(ex.engine_init(log2, workerCount, 1));
  ex.__stack_pointer.value = ex.worker_stack_top(workerCount);
  await Promise.all(Array.from({length: workerCount}, (_, id) => new Promise((resolve, reject) => {
    const worker = new Worker(new URL('compute-worker.js', BASE));
    worker.onmessage = ({data}) => {
      if (data.ready !== undefined) resolve();
      else if (data.done !== undefined) jobDone(data.done);
    };
    worker.onerror = event => reject(new Error(event.message || 'compute worker failed'));
    worker.postMessage({module, memory, id});
    computeWorkers.push(worker);
  })));
}

async function bootSingle(budgetBytes) {
  const module = await WebAssembly.compileStreaming(fetch(new URL('engine-simd.wasm', BASE)));
  workerCount = 1;
  memory = null;
  const instance = new WebAssembly.Instance(module, {env: {host_write(pointer, length) {
    saveChunks?.push(new Uint8Array(instance.exports.memory.buffer, pointer, length).slice());
  }}});
  ex = instance.exports;
  memory = ex.memory;
  let budget = Math.min(budgetBytes, 512 << 20), log2 = 0;
  for (;;) {
    log2 = 0;
    for (let l = 12; l <= 30; ++l) if (Number(ex.layout_bytes(l, 1)) <= budget) log2 = l;
    if (!log2) throw new EngineError(ERROR.MEMORY, 'browser');
    const needed = Math.ceil(Number(ex.layout_bytes(log2, 1)) / 65536) - memory.buffer.byteLength / 65536;
    try { if (needed > 0) memory.grow(needed); break; }
    catch { if (budget <= 32 << 20) throw new EngineError(ERROR.MEMORY, 'browser'); budget /= 2; }
  }
  check(ex.engine_init(log2, 1, 0));
}

class EngineError extends Error {
  constructor(code, detail) { super(`engine error ${code}`); this.code = code; this.detail = detail; }
}
function check(status) {
  if (status) throw new EngineError(status, status === ERROR.RULE ? ex.last_rule_error() : undefined);
  return status;
}

// ---- Jobs ---------------------------------------------------------------------------

function jobDone(job) {
  const waiter = jobWaiters.get(job);
  if (waiter) { jobWaiters.delete(job); waiter(); } else finishedJobs.add(job);
}
function waitJob(job) {
  if (!threaded) { ex.job_run_inline(job); return Promise.resolve(); }
  if (ex.job_state(job) === 3 && finishedJobs.delete(job)) return Promise.resolve();
  return new Promise(resolve => {
    if (finishedJobs.delete(job)) resolve(); else jobWaiters.set(job, resolve);
  });
}

// Steps the universe by 2^k; collects and retries once when memory runs out.
let busy = Promise.resolve();
function exclusive(task) {
  const run = busy.then(task, task);
  busy = run.catch(() => {});
  return run;
}

function stepPower(k) { return mega ? megaAdvance(1n << BigInt(k)) : enginePower(k); }

async function enginePower(k) {
  for (let attempt = 0; attempt < 3; ++attempt) {
    let status;
    if (ex.grid_info()) status = ex.raster_run(k);  // bounded grid: raster engine on this thread
    else if (threaded) {
      const job = ex.step_start(k);
      if (job < 0) status = -job;
      else { await waitJob(job); status = ex.step_complete(job); }
    } else status = ex.step_inline(k);
    if (status !== ERROR.MEMORY) { check(status); return; }
    // Memory pressure: drop history keyframes, collect, retry.
    history.shed();
    ex.collect();
  }
  throw new EngineError(ERROR.MEMORY);
}

// Advances exactly `distance` generations, as binary powers (plan 6.1:
// steps that are not a power of two are split).
async function advance(distance) {
  if (mega) return megaAdvance(distance);
  let d = BigInt(distance);
  const limit = ex.grid_info() ? RASTER_CHUNK : 60;
  while (d > 0n) {
    let k = 0;
    while (k < limit && (1n << BigInt(k + 1)) <= d) ++k;
    await stepPower(k);
    d -= 1n << BigInt(k);
  }
}

// ---- History ------------------------------------------------------------------------

// Each held state remembers its rule, so undoing a rule change (including a
// torus or bounded grid, which is part of the rule) restores the rule too,
// and whether megacells ran it: their meta rule and block and, when known,
// the meta pattern of its megatick; and the scale of its cells.
const heldInfo = new Map();
const currentRule = () => readText(ex.get_rule());
const history = createHistory({
  hold: () => {
    const h = ex.root_hold();
    if (!h) return h;
    const known = mega && megaMeta && megaMeta.gen === boundaryOf(ex.generation());
    heldInfo.set(h, {rule: currentRule(), mega, scale,
      meta: known ? {handle: ex.root_dup(megaMeta.handle), gen: megaMeta.gen} : null});
    return h;
  },
  drop: handle => {
    if (!handle) return;
    ex.root_drop(handle);
    const meta = heldInfo.get(handle)?.meta;
    if (meta) ex.root_drop(meta.handle);
    heldInfo.delete(handle);
  },
  restore: (handle, gen) => {
    check(ex.root_restore(handle, BigInt(gen)));
    const info = heldInfo.get(handle);
    if (info && info.rule !== currentRule()) check(ex.set_rule(writeText(info.rule)));
    if (info) ({mega, scale} = info);
    dropMeta();
    if (mega && info?.meta) setMeta(ex.root_dup(info.meta.handle), info.meta.gen);
  },
  generation: () => ex.generation(),
});

// Back to a keyframe of the current segment, to step forward from: the rule
// is the same throughout a segment, the block of megacells is not.
function restoreKey(key) {
  check(ex.root_restore(key.handle, key.gen));
  mega = heldInfo.get(key.handle).mega;
}

// ---- Megacells (plan 7) ---------------------------------------------------------------------
//
// The engine runs the megafied universe under B3/S23; `mega.rule` is the meta
// rule. Megacell (i, j) covers the cells from (32768 i, 32768 j) and stands
// for cell (i, j) of the meta pattern; a megatick is 2^24 generations, and
// the megafied generation is the meta generation times 2^24. Steps never
// cross a megatick boundary. At each boundary the meta states are read and
// the universe is built afresh from the template as a block of megacells
// around the pattern (mega-region.js). The block depends on the previous one,
// so that it stands still around an oscillator; `mega.region` is therefore
// part of the state: every boundary state is a function of the meta pattern
// and the block before it, and held states and snapshots keep the block
// (history stays consistent).

const TICK = 1n << 24n, MEGA_MAX_K = 24;
let mega = null;       // {rule, region} while megacells are on; replaced, never modified (held states share it)
// How often the universe's cells were megafied: dissolving keeps it, as the
// cells stay. The app's view and speed follow it, not `mega`.
let scale = 0;
let megaMeta = null;   // {handle, gen}: the meta pattern at the last boundary
let megaShown = null;  // {handle, gen}: the next one, as the diamonds show it late in the megatick from `gen`

function dropMeta() {
  if (megaMeta) ex.root_drop(megaMeta.handle);
  if (megaShown) ex.root_drop(megaShown.handle);
  megaMeta = megaShown = null;
}
function setMeta(handle, gen) { dropMeta(); megaMeta = {handle, gen}; }
const boundaryOf = g => g - g % TICK;

// Runs a core call that may run out of memory: sheds keyframes, collects, retries.
function withMemory(call) {
  for (let attempt = 0; ; ++attempt) {
    const status = call();
    if (status !== ERROR.MEMORY || attempt >= 2) return check(status);
    history.shed();
    ex.collect();
  }
}

// The template and the display deltas (core/mega.c) ship with the release.
async function loadTemplate() {
  if (!ex.mega_has_template()) await loadMegaFile('megacell.rle', handle => ex.mega_template(handle));
  if (!ex.mega_has_display()) await loadMegaFile('megacell-display.rle', handle => ex.mega_display(handle));
}
async function loadMegaFile(name, take) {
  const response = await fetch(new URL(name, BASE));
  if (!response.ok) throw new EngineError(ERROR.FORMAT);
  const bytes = new Uint8Array(await response.arrayBuffer());
  check(ex.file_load_begin(FORMATS.rle));
  try {
    for (let at = 0; at < bytes.length; at += 1 << 20) {
      const part = bytes.subarray(at, Math.min(bytes.length, at + (1 << 20)));
      transfer(part.length).set(part);
      check(ex.file_load_feed(part.length));
    }
    check(ex.file_load_end());
  } catch (error) { ex.file_load_cancel(); throw error; }
  const handle = ex.file_load_hold();
  if (!handle) throw new EngineError(ERROR.MEMORY);
  try { withMemory(() => take(handle)); } finally { ex.root_drop(handle); }
}

// Megafies the held meta pattern under `rule`; `previous` is the block of the
// last build, if any. Returns the new `mega` state.
function megaBuild(metaHandle, rule, previous = null) {
  const region = megaRegion(ex.root_bounds(metaHandle) ? readRect() : null, previous);
  withMemory(() => ex.mega_build_universe(metaHandle, writeText(rule), ...region));
  return {rule, region};
}

function megaRead() {
  for (let attempt = 0; attempt < 3; ++attempt) {
    const handle = ex.mega_read_root(0, 0);
    if (handle) return handle;
    history.shed();
    ex.collect();
  }
  throw new EngineError(ERROR.MEMORY);
}

function megaBoundary() {
  const meta = megaRead();
  setMeta(meta, ex.generation());
  mega = megaBuild(meta, mega.rule, mega.region);
}

// Advances by `distance` generations in aligned powers of two that stop at
// every megatick boundary.
async function megaAdvance(distance) {
  let d = BigInt(distance);
  while (d > 0n) {
    const g = ex.generation();
    const left = TICK - g % TICK, span = d < left ? d : left;
    let k = 0;
    while (k < MEGA_MAX_K && (1n << BigInt(k + 1)) <= span && g % (1n << BigInt(k + 1)) === 0n) ++k;
    await enginePower(k);
    d -= 1n << BigInt(k);
    if (ex.generation() % TICK === 0n) megaBoundary();
  }
}

// Makes sure the meta pattern of the current megatick is known: it is
// recomputed from the nearest keyframe at or before the boundary. Without
// one (a redone run that ended mid-tick) it stays unknown until the next
// boundary.
async function refreshMeta() {
  if (!mega) { dropMeta(); return; }
  const g = ex.generation(), b = boundaryOf(g);
  if (megaMeta?.gen === b) return;
  dropMeta();
  if (g === b) { setMeta(megaRead(), g); return; }
  const key = history.nearest(b);
  if (!key) return;
  const here = ex.root_hold(), megaHere = mega;
  try {
    restoreKey(key);
    await megaAdvance(b - key.gen);
    if (!megaMeta) setMeta(megaRead(), b);
  } finally {
    mega = megaHere;
    check(ex.root_restore(here, g));
    ex.root_drop(here);
  }
}

// Leaves megacells without an undo step of its own (load, soup and clear
// replace the universe): the meta rule becomes the rule again.
function leaveMega() {
  scale = 0;
  if (!mega) return;
  check(ex.set_rule(writeText(mega.rule)));
  mega = null;
  dropMeta();
}

// ---- Simulation loop ------------------------------------------------------------------
//
// Speed index (logarithmic): 0..5 are 1, 2, 4, 8, 15 and 30 generations per
// second; 6 is one generation per frame (about 60/s); 6 + k is 2^k
// generations per frame ("hyperspeed"), up to k = 60.

const RATES = [1, 2, 4, 8, 15, 30];
let running = false, speed = 6, loopToken = 0;
let measured = {gens: 0n, since: 0, rate: 0};

// Megacells run at most 2^MEGA_RUN_K generations (2^6 megaticks) per frame:
// each megatick is a rebuild, and the frame holds the engine meanwhile.
const MEGA_RUN_K = 30;
function stepExponent() { return speed <= 6 ? 0 : Math.min(mega ? MEGA_RUN_K : 60, speed - 6); }

// The raster engine (bounded grids) costs time per generation, unlike
// Hashlife: its step grows and shrinks with the measured time per frame, up
// to the chosen speed. Large distances (goto) go in chunks of 2^RASTER_CHUNK.
const RASTER_CHUNK = 10;
let rasterK = 0;
function effectiveExponent() { return ex.grid_info() ? Math.min(stepExponent(), rasterK) : stepExponent(); }
function adaptRaster(ms) {
  if (ms > 40 && rasterK > 0) --rasterK;
  else if (ms < 10 && rasterK < Math.min(stepExponent(), 30)) ++rasterK;
}
function gridInfo() {
  const topology = ex.grid_info();
  if (!topology) return null;
  const v = new BigInt64Array(memory.buffer, transferAddress, 4);
  return {torus: topology === 1, x0: v[0], y0: v[1], x1: v[2], y1: v[3]};
}

async function runLoop(token) {
  measured = {gens: 0n, since: performance.now(), rate: 0};
  while (running && token === loopToken) {
    const t0 = performance.now();
    const k = effectiveExponent();
    try {
      await exclusive(() => stepPower(k));
      if (ex.grid_info()) adaptRaster(performance.now() - t0);
    } catch (error) {
      running = false;
      post({event: 'error', code: error.code ?? 0, message: String(error.message)});
      break;
    }
    history.record();
    measured.gens += 1n << BigInt(k);
    const now = performance.now();
    if (now - measured.since > 500) {
      measured.rate = Number(measured.gens) / ((now - measured.since) / 1000);
      measured = {gens: 0n, since: now, rate: measured.rate};
    }
    universeChanged();
    const interval = speed < 6 ? 1000 / RATES[speed] : 1000 / 60;
    const wait = Math.max(0, interval - (performance.now() - t0));
    await new Promise(resolve => setTimeout(resolve, wait));
  }
  publishState();
}

function setRunning(value) {
  if (running === value) return;
  running = value;
  // Published at once both ways: a step (a megatick) can take seconds.
  if (running) runLoop(++loopToken); else ++loopToken;
  publishState();
}

// ---- Universe changes, state, rendering ------------------------------------------------

let stateTimer = 0, revision = 0;
function universeChanged() {
  ++revision;
  renderPort?.postMessage({type: 'changed', revision});
  if (!stateTimer) stateTimer = setTimeout(() => { stateTimer = 0; publishState(); }, running ? 100 : 0);
}

function state() {
  return {
    event: 'state', running, speed, step: effectiveExponent(), grid: gridInfo(),
    generation: ex.generation(), population: ex.population(),
    saturated: ex.population() >= (1n << 56n) - 1n,
    rate: running ? measured.rate : 0,
    rule: mega ? mega.rule : readText(ex.get_rule()),
    mega: mega ? {tick: ex.generation() / TICK, phase: Number(ex.generation() % TICK) / Number(TICK),
      population: megaMeta ? ex.root_population(megaMeta.handle) : null} : null,
    scale,
    memory: ex.memory_in_use() / ex.memory_capacity(),
    canUndo: !!history.canUndo, canRedo: history.canRedo,
    g0: history.g0, historyEnd: history.end,
    engine: ex.grid_info() ? 'raster' : 'hashlife', threaded, workers: threaded ? workerCount : 0,
  };
}
function publishState() { post(state()); }
function post(message) { self.postMessage(message); }

// Extraction for the render worker: one request at a time; the newest
// pending request wins. Two view buffers alternate; one held by the render
// worker until it releases it.
let extractPending = null, extracting = false, exportExtraction = false;
const bufferHeld = [false, false];
let nextBuffer = 0;

function requestExtraction(request) {
  extractPending = request;
  pumpExtraction();
}

async function pumpExtraction() {
  if (extracting || exportExtraction || !extractPending || !ex) return;
  const buffer = !bufferHeld[nextBuffer] ? nextBuffer : !bufferHeld[1 - nextBuffer] ? 1 - nextBuffer : -1;
  if (buffer < 0) return;
  const request = extractPending;
  extractPending = null;
  extracting = true;
  try {
    const width = Math.min(request.width, 16384), height = Math.min(request.height, Math.floor(viewCapacity / Math.max(1, width)));
    const generation = ex.generation(), at = revision;
    const meta = await metaSamples(request, width, height, buffer);
    const job = await exclusive(async () => {
      const job = ex.extract_start(request.z, BigInt(request.sx0), BigInt(request.sy0), width, height, buffer);
      if (job < 0) throw new EngineError(-job);
      return job;
    });
    await waitJob(job);
    ex.job_release(job);
    bufferHeld[buffer] = true;
    nextBuffer = 1 - buffer;
    const address = ex.view_address(buffer);
    const message = {type: 'frame', id: request.id, buffer, z: request.z, sx0: request.sx0, sy0: request.sy0,
      width, height, generation, revision: at, address, meta};
    const moved = meta ? [meta.bytes] : [];
    if (threaded) renderPort.postMessage(message, moved);
    else {
      // No shared memory: copy the samples and transfer them.
      const bytes = heapView().slice(address, address + width * height);
      bufferHeld[buffer] = false;
      renderPort.postMessage({...message, bytes: bytes.buffer}, [bytes.buffer, ...moved]);
    }
  } catch (error) {
    renderPort?.postMessage({type: 'extract-failed', id: request.id});
    post({event: 'error', code: error.code ?? 0, message: String(error.message)});
  } finally {
    extracting = false;
    if (extractPending) pumpExtraction();
  }
}

// The meta display (plan 7): from 512 device px per megacell down, the
// renderer cross-fades to the meta pattern the diamonds show. Its samples
// cover 2^z cells like the universe's, so a sample is one megacell at z = 15
// and the coordinates match. Copied out of the view buffer before the main
// extraction uses it.
const META_FADE_Z = 5;
// Switched off for now: the user wants to judge the zoom without the meta
// display (true brings it back unchanged).
const META_OVERLAY = false;
// The circuitry redraws its diamonds for the next state between about 557,000
// and 754,000 generations into a megatick; the meta display follows from here.
const SHOWN_PHASE = 3n << 18n;
// The meta pattern the diamonds show now: the one of the last boundary, or,
// late in the megatick, the next one read from the diamonds.
function shownMeta() {
  if (!megaMeta) return 0;
  const g = ex.generation();
  if (boundaryOf(g) !== megaMeta.gen || g - megaMeta.gen < SHOWN_PHASE) return megaMeta.handle;
  if (megaShown?.gen !== megaMeta.gen) {
    if (megaShown) ex.root_drop(megaShown.handle);
    const handle = ex.mega_read_root(0, 1);
    megaShown = handle ? {handle, gen: megaMeta.gen} : null;
    if (!handle) return megaMeta.handle;  // out of memory: the boundary's pattern
  }
  return megaShown.handle;
}
async function metaSamples(request, width, height, buffer) {
  if (!META_OVERLAY || !mega || !megaMeta || request.z < META_FADE_Z) return null;
  const shift = Math.max(0, 15 - request.z), zm = Math.max(0, request.z - 15);
  const sx0 = BigInt(request.sx0) >> BigInt(shift), sy0 = BigInt(request.sy0) >> BigInt(shift);
  const w = Math.min(width, (width >> shift) + 2), h = Math.min(height, (height >> shift) + 2);
  const job = await exclusive(async () => {
    const handle = shownMeta();
    if (!handle) return -1;
    const job = ex.extract_root_start(handle, zm, sx0, sy0, w, h, buffer);
    if (job < 0) throw new EngineError(-job);
    return job;
  });
  if (job < 0) return null;
  await waitJob(job);
  ex.job_release(job);
  const address = ex.view_address(buffer);
  return {z: zm + 15, sx0, sy0, width: w, height: h, bytes: heapView().slice(address, address + w * h).buffer};
}

function onRenderMessage({data}) {
  if (data.type === 'extract') requestExtraction(data);
  else if (data.type === 'release') { bufferHeld[data.buffer] = false; pumpExtraction(); }
}

// ---- Editing ----------------------------------------------------------------------------

// Every edit pauses the simulation first (plan 3). Megacells allow no
// edits: the next rebuild would drop them, or they would break the
// circuitry (dissolving them first gives plain cells). Load, soup and clear replace the
// universe and leave megacells instead.
function edit(label, apply, replaces = false) {
  setRunning(false);
  if (mega && !replaces) return Promise.reject(new EngineError(ERROR.LOCKED, 'edit'));
  return exclusive(() => {
    const changed = history.edit(label, apply);
    if (changed) universeChanged();
    return changed;
  });
}

// 64-bit FNV-1a of the seed text (plan 9.4); the core expands it with
// SplitMix64 into xoshiro256**.
export function seedHash(text) {
  let h = 0xcbf29ce484222325n;
  for (const byte of new TextEncoder().encode(String(text))) {
    h ^= BigInt(byte);
    h = (h * 0x100000001b3n) & 0xffffffffffffffffn;
  }
  return h;
}
const SYMMETRIES = ['C1', 'C2', 'C4', 'D2', 'D4', 'D8'];
const TRANSFORMS = {cw: 0, ccw: 1, flipH: 2, flipV: 3, turn: 4};
const PASTE_MODES = {or: 0, copy: 1, xor: 2};

function readRect() {
  const v = new BigInt64Array(memory.buffer, transferAddress, 4);
  return {x0: v[0], y0: v[1], x1: v[2], y1: v[3]};
}
function big(r) { return [BigInt(r.x0), BigInt(r.y0), BigInt(r.x1), BigInt(r.y1)]; }

// The live cells relative to their bounding box, hashed (analysis).
function signature() {
  if (!ex.bounds()) return null;
  const r = readRect();
  const handle = ex.root_hold();
  try {
    const count = ex.root_cells(handle);
    if (count > 100000) return {count, hash: 0, w: r.x1 - r.x0, h: r.y1 - r.y0, x0: r.x0, y0: r.y0};
    const cells = new Int32Array(memory.buffer, transferAddress, count * 2);
    let hash = 0x811c9dc5;
    for (let i = 0; i < cells.length; ++i) hash = Math.imul(hash ^ cells[i], 0x01000193);
    return {count, hash, w: r.x1 - r.x0, h: r.y1 - r.y0, x0: r.x0, y0: r.y0};
  } finally { ex.root_drop(handle); }
}

// The internal clipboard: a held root plus its bounding box (plan 9.3).
let clipboard = null;
function setClipboard(handle) {
  if (clipboard) ex.root_drop(clipboard.handle);
  clipboard = null;
  if (!handle) return null;
  if (!ex.root_bounds(handle)) { ex.root_drop(handle); return null; }
  clipboard = {handle, ...readRect()};
  return clipboardInfo();
}
// Size and (for previews) the cells relative to the top-left corner.
function clipboardInfo() {
  if (!clipboard) return null;
  const n = ex.root_cells(clipboard.handle);
  const width = clipboard.x1 - clipboard.x0 + 1n, height = clipboard.y1 - clipboard.y0 + 1n;
  const cells = n <= 200000 ? new Int32Array(memory.buffer, transferAddress, n * 2).slice() : null;
  return {width, height, count: n, cells};
}

function setCells(cells) {
  // cells: flat array [x0, y0, v0, x1, y1, v1, ...] with BigInt coordinates.
  for (let i = 0; i < cells.length; i += 3) check(ex.set_cell(cells[i], cells[i + 1], cells[i + 2]));
}

// ---- Files ---------------------------------------------------------------------------------

async function loadBytes(bytes, format = 'auto') {
  setRunning(false);
  return exclusive(() => {
    const code = FORMATS[format] ?? 0;
    check(ex.file_load_begin(code));
    const chunk = 1 << 20;
    try {
      for (let at = 0; at < bytes.length; at += chunk) {
        const part = bytes.subarray(at, Math.min(bytes.length, at + chunk));
        transfer(part.length).set(part);
        check(ex.file_load_feed(part.length));
      }
      check(ex.file_load_end());
    } catch (error) {
      ex.file_load_cancel();
      throw error;
    }
    const comment = readText(ex.file_load_comment());
    const detected = Object.keys(FORMATS).find(key => FORMATS[key] === ex.file_load_format()) ?? 'rle';
    const commit = () => { check(ex.file_load_commit()); mega = null; scale = 0; dropMeta(); return true; };
    // Loading a file is an undoable edit; it starts a fresh run segment.
    history.edit('load', commit);
    universeChanged();
    return {comment, format: detected, rule: readText(ex.get_rule())};
  });
}

function saveBytes(format, handle = 0) {
  return exclusive(() => {
    const chunks = saveChunks = [];
    try { check(ex.file_save(FORMATS[format], handle)); }
    finally { saveChunks = null; }
    const total = chunks.reduce((n, c) => n + c.length, 0);
    const out = new Uint8Array(total);
    let at = 0;
    for (const c of chunks) { out.set(c, at); at += c.length; }
    return out;
  });
}

// ---- API --------------------------------------------------------------------------------------

const api = {
  boot,
  connectRender(port) { renderPort = port; renderPort.onmessage = onRenderMessage; return {viewCapacity, memory: threaded ? memory : null}; },
  state,
  play() { setRunning(true); return true; },
  pause() { setRunning(false); return true; },
  toggle() { setRunning(!running); return running; },
  setSpeed(value) { speed = Math.max(0, Math.min(66, value | 0)); publishState(); return speed; },
  async stepOnce() {
    setRunning(false);
    await exclusive(() => stepPower(effectiveExponent()));
    history.record();
    universeChanged();
    return true;
  },
  // Step back by the current step size, within the run segment.
  async stepBack() {
    setRunning(false);
    const target = ex.generation() - (1n << BigInt(effectiveExponent()));
    return api.goto(target < history.g0 ? history.g0 : target);
  },
  // Go to a generation: backwards within the segment (rewind/scrub), or
  // forwards by computing.
  async goto(target) {
    setRunning(false);
    target = BigInt(target);
    await exclusive(async () => {
      const now = ex.generation();
      if (target < now) {
        const key = history.nearest(target);
        if (!key) throw new EngineError(ERROR.ARGUMENT, 'before-segment');
        restoreKey(key);
      }
      await advance(target - ex.generation());
      await refreshMeta();
      history.record();
    });
    universeChanged();
    return ex.generation();
  },
  async setCells(label, cells) { return edit(label, () => { setCells(cells); return true; }); },

  // ---- Selection and editing (plan 9.3) ----
  copy(rect) {
    return exclusive(() => setClipboard(ex.edit_copy(...big(rect))));
  },
  async cut(rect) {
    const info = await api.copy(rect);
    await edit('cut', () => { check(ex.edit_clear_rect(...big(rect), 1)); return true; });
    return info;
  },
  clearRect(rect, inside = true) {
    return edit('clear', () => { check(ex.edit_clear_rect(...big(rect), inside ? 1 : 0)); return true; });
  },
  // Pastes the clipboard with its top-left corner at (x, y).
  paste(x, y, mode = 'or') {
    if (!clipboard) return false;
    const dx = BigInt(x) - clipboard.x0, dy = BigInt(y) - clipboard.y0;
    const dest = [BigInt(x), BigInt(y), BigInt(x) + clipboard.x1 - clipboard.x0, BigInt(y) + clipboard.y1 - clipboard.y0];
    return edit('paste', () => { check(ex.edit_paste_root(clipboard.handle, dx, dy, PASTE_MODES[mode] ?? 0, ...dest)); return true; });
  },
  clipboardInfo() { return clipboardInfo(); },

  // One frame of samples for the video export (plan 9.6), copied out. The
  // renderer's extractions wait meanwhile; it holds at most one buffer.
  async samples(request) {
    exportExtraction = true;
    try {
      while (extracting) await new Promise(resolve => setTimeout(resolve, 2));
      const buffer = bufferHeld[0] ? 1 : 0;
      if (bufferHeld[buffer]) throw new EngineError(ERROR.BUSY);
      const width = Math.min(request.width, 16384), height = Math.min(request.height, Math.floor(viewCapacity / Math.max(1, width)));
      const job = await exclusive(async () => {
        const job = ex.extract_start(request.z, BigInt(request.sx0), BigInt(request.sy0), width, height, buffer);
        if (job < 0) throw new EngineError(-job);
        return job;
      });
      await waitJob(job);
      ex.job_release(job);
      const address = ex.view_address(buffer);
      return {z: request.z, sx0: request.sx0, sy0: request.sy0, width, height, bytes: heapView().slice(address, address + width * height)};
    } finally {
      exportExtraction = false;
      pumpExtraction();
    }
  },
  // After a hot swap or an autosave restore: the saved generation and scale, a fresh history.
  setGeneration(g, savedScale = 0) {
    return exclusive(() => { ex.set_generation(BigInt(g)); scale = savedScale; history.reset(); universeChanged(); return true; });
  },
  // Oscillator and spaceship detection (plan 9.5): each generation is
  // re-anchored at its bounding box before it is compared with the start.
  // The universe is restored afterwards.
  analyze(limit = 4096) {
    setRunning(false);
    return exclusive(async () => {
      const start = ex.root_hold(), generation = ex.generation(), megaHere = mega;
      try {
        const first = signature();
        if (!first) return {kind: 'empty'};
        if (first.count > 100000) return {kind: 'none', limit: 0};
        for (let p = 1; p <= limit; ++p) {
          await stepPower(0);
          const s = signature();
          if (!s) return {kind: 'none', limit: p};
          if (s.hash === first.hash && s.count === first.count && s.w === first.w && s.h === first.h) {
            const dx = s.x0 - first.x0, dy = s.y0 - first.y0;
            if (dx === 0n && dy === 0n) return {kind: p === 1 ? 'still' : 'oscillator', period: p};
            return {kind: 'spaceship', period: p, dx, dy};
          }
        }
        return {kind: 'none', limit};
      } finally {
        mega = megaHere;
        check(ex.root_restore(start, generation));
        ex.root_drop(start);
        universeChanged();
      }
    });
  },
  // Reads pattern text (RLE and the other formats) into the clipboard.
  clipboardFromBytes(bytes) {
    return exclusive(() => {
      check(ex.file_load_begin(0));
      try {
        for (let at = 0; at < bytes.length; at += 1 << 20) {
          const part = bytes.subarray(at, Math.min(bytes.length, at + (1 << 20)));
          transfer(part.length).set(part);
          check(ex.file_load_feed(part.length));
        }
        check(ex.file_load_end());
      } catch (error) { ex.file_load_cancel(); throw error; }
      return setClipboard(ex.file_load_hold());
    });
  },
  // The clipboard as RLE text (for the system clipboard).
  clipboardText() {
    if (!clipboard) return '';
    return exclusive(() => {
      const chunks = saveChunks = [];
      try { check(ex.file_save(FORMATS.rle, clipboard.handle)); } finally { saveChunks = null; }
      return chunks.map(c => new TextDecoder().decode(c)).join('');
    });
  },
  // Rotates or mirrors the selection; returns the new selection rectangle.
  async transform(rect, op) {
    let out = null;
    await edit('transform', () => { check(ex.edit_turn(...big(rect), TRANSFORMS[op] ?? 0)); out = readRect(); return true; });
    return out;
  },
  randomFill(rect, density, seed, symmetry = 'C1', label = 'fill') {
    const d = Math.max(0, Math.min(0xffffffff, Math.round(density * 2 ** 32)));
    const sym = Math.max(0, SYMMETRIES.indexOf(symmetry));
    return edit(label, () => { check(ex.edit_random_fill(...big(rect), d, seedHash(seed), sym)); return true; });
  },
  // A fresh soup centred on the origin, replacing the universe (plan 9.4).
  soup({size, density, seed, symmetry}) {
    const half = BigInt(Math.floor(size / 2));
    const rect = {x0: -half, y0: -half, x1: -half + BigInt(size) - 1n, y1: -half + BigInt(size) - 1n};
    const d = Math.max(0, Math.min(0xffffffff, Math.round(density * 2 ** 32)));
    const sym = Math.max(0, SYMMETRIES.indexOf(symmetry));
    return edit('soup', () => {
      leaveMega();
      ex.clear_universe();
      check(ex.edit_random_fill(...big(rect), d, seedHash(seed), sym));
      return true;
    }, true);
  },
  getCell(x, y) { return ex.get_cell(BigInt(x), BigInt(y)); },
  bounds() {
    if (!ex.bounds()) return null;
    const v = new BigInt64Array(memory.buffer, transferAddress, 4);
    return {x0: v[0], y0: v[1], x1: v[2], y1: v[3]};
  },
  async clear() { return edit('clear', () => { leaveMega(); ex.clear_universe(); return true; }, true); },
  async setRule(text) {
    if (mega) throw new EngineError(ERROR.LOCKED, 'rule');
    const length = writeText(text);
    const status = ex.check_rule(length);
    if (status) throw new EngineError(ERROR.RULE, status);
    return edit('rule', () => { check(ex.set_rule(writeText(text))); return true; });
  },
  checkRule(text) { return ex.check_rule(writeText(text)); },
  async undo() { setRunning(false); const label = await exclusive(async () => { const l = history.undo(); await refreshMeta(); return l; }); universeChanged(); return label; },
  async redo() { setRunning(false); const label = await exclusive(async () => { const l = history.redo(); await refreshMeta(); return l; }); universeChanged(); return label; },

  // ---- Megacells (plan 7) ----
  // Turns the universe into megacells running it. `fresh` (after a restore)
  // starts a new history instead of recording an undo step; `region` is the
  // snapshot's block.
  async megaOn({fresh = false, region = null} = {}) {
    setRunning(false);
    const done = await exclusive(async () => {
      if (mega) return false;
      const rule = currentRule();
      if (ex.mega_check_rule(writeText(rule))) throw new EngineError(ERROR.LOCKED, 'mega-rule');
      const g = ex.generation();
      if (g >= 1n << 38n) throw new EngineError(ERROR.TOO_LARGE);
      await loadTemplate();
      const meta = ex.root_hold();
      let failure = null, kept = false;
      try {
        history.edit('megacells', () => {
          try {
            const built = megaBuild(meta, rule, region?.map(BigInt));
            check(ex.set_rule(writeText('B3/S23')));
            ex.set_generation(g * TICK);
            mega = built;
            ++scale;
            setMeta(meta, g * TICK);
            kept = true;
            return true;
          } catch (error) { failure = error; return false; }
        });
      } finally { if (!kept) ex.root_drop(meta); }
      if (failure) throw failure;
      if (fresh) history.reset();
      return true;
    });
    universeChanged();
    return done && state();
  },
  // Back to plain cells: the meta pattern of the current megatick, at the
  // meta generation.
  async megaOff() {
    setRunning(false);
    const done = await exclusive(async () => {
      if (!mega) return false;
      await refreshMeta();
      if (!megaMeta) await megaAdvance(TICK - ex.generation() % TICK);
      const {handle, gen} = megaMeta, rule = mega.rule;
      history.edit('megacells', () => {
        check(ex.root_restore(handle, gen / TICK));
        check(ex.set_rule(writeText(rule)));
        mega = null;
        --scale;
        dropMeta();
        return true;
      });
      return true;
    });
    universeChanged();
    return done && state();
  },
  // Leaves megacells but keeps the universe as it is, at any point of a
  // megatick: its cells become plain cells under B3/S23, free to edit, and
  // nothing rebuilds them any more.
  async megaDissolve() {
    setRunning(false);
    const done = await exclusive(() => mega ? history.edit('dissolve', () => { mega = null; dropMeta(); return true; }) : false);
    universeChanged();
    return done && state();
  },
  load(bytes, format) { return loadBytes(bytes, format); },
  save(format) { return saveBytes(format); },
  stats() {
    const n = ex.stats();
    const v = new BigUint64Array(memory.buffer, transferAddress, n * 7);
    const workers = [];
    for (let i = 0; i < n; ++i) workers.push({tasks: v[i * 7], steals: v[i * 7 + 1], attempts: v[i * 7 + 2], serial: v[i * 7 + 3], kernel: v[i * 7 + 4], nodes: v[i * 7 + 5], waits: v[i * 7 + 6]});
    return {workers, gcs: ex.gc_count(), inUse: ex.memory_in_use(), capacity: ex.memory_capacity()};
  },
  // Serializes the state for a hot swap or autosave (plan 5.3, 9.2).
  // With megacells: the meta pattern of the current megatick, its rule and its
  // block as strings (the restore megafies it again).
  async snapshot() {
    if (mega) {
      await exclusive(async () => {
        await refreshMeta();
        if (!megaMeta) await megaAdvance(TICK - ex.generation() % TICK);
      });
      const {handle, gen} = megaMeta;
      return {mc: await saveBytes('mc', handle), generation: gen / TICK, mega: mega.rule, region: mega.region.map(String), scale};
    }
    return {mc: await saveBytes('mc'), generation: ex.generation(), mega: null, scale};
  },
  shutdown() {
    setRunning(false);
    if (threaded) {
      ex.engine_shutdown();
      for (const w of computeWorkers) w.terminate();
      computeWorkers = [];
    }
    return true;
  },
};

self.onmessage = async ({data}) => {
  const {id, method, args = []} = data;
  try {
    const result = await api[method](...args);
    if (id !== undefined) self.postMessage({id, result});
  } catch (error) {
    if (id !== undefined) self.postMessage({id, error: {message: String(error.message ?? error), code: error.code ?? 0, detail: error.detail}});
  }
};
