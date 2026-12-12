// WASM smoke test, run by the build in the system JavaScriptCore shell for
// both engine variants (the prelude defines moduleBytes and report). It runs
// the engine single-threaded (engine_init with threaded = 0): a glider,
// a file round trip and the editing exports.

const ascii = text => Uint8Array.from(text, c => c.charCodeAt(0));
const unascii = bytes => String.fromCharCode(...bytes);
function assert(condition, message) { if (!condition) throw new Error(`wasm-smoke: ${message}`); }

const module = new WebAssembly.Module(moduleBytes);
const importsMemory = WebAssembly.Module.imports(module).some(i => i.kind === 'memory');
let memory, ex, written = [];
const env = {host_write(pointer, length) { written.push(new Uint8Array(memory.buffer, pointer, length).slice()); }};
if (importsMemory) {
  const probe = new WebAssembly.Memory({initial: 64, maximum: 64, shared: true});
  const probeEx = new WebAssembly.Instance(module, {env: {memory: probe, host_write() {}}}).exports;
  const pages = Math.ceil(Number(probeEx.layout_bytes(14, 1)) / 65536);
  memory = new WebAssembly.Memory({initial: pages, maximum: pages, shared: true});
  ex = new WebAssembly.Instance(module, {env: {memory, ...env}}).exports;
  ex.init_memory();
  assert(ex.threads_supported() === 1, 'threaded module reports threads');
} else {
  ex = new WebAssembly.Instance(module, {env}).exports;
  memory = ex.memory;
  const needed = Math.ceil(Number(ex.layout_bytes(14, 1)) / 65536) - memory.buffer.byteLength / 65536;
  if (needed > 0) memory.grow(needed);
}
assert(ex.engine_init(14, 1, 0) === 0, 'engine_init');
const transfer = ex.transfer_address();
const writeText = text => { const b = ascii(text); new Uint8Array(memory.buffer, transfer, b.length).set(b); return b.length; };
const readString = n => unascii(new Uint8Array(memory.buffer, transfer, n));
const rect = () => Array.from(new BigInt64Array(memory.buffer, transfer, 4));

// Glider: moves (1, 1) every 4 generations.
for (const [x, y] of [[1, 0], [2, 1], [0, 2], [1, 2], [2, 2]]) assert(ex.set_cell(BigInt(x), BigInt(y), 1) === 0, 'set_cell');
assert(ex.population() === 5n, 'glider population');
for (let i = 0; i < 25; ++i) assert(ex.step_inline(2) === 0, 'step');
assert(ex.generation() === 100n, 'generation');
assert(ex.bounds() === 1, 'bounds');
let [x0, y0, x1, y1] = rect();
assert(x0 === 25n && y0 === 25n && x1 === 27n && y1 === 27n, `glider at ${x0},${y0}`);

// Rules.
assert(ex.check_rule(writeText('B36/S23')) === 0, 'highlife accepted');
assert(ex.check_rule(writeText('B0/S8')) !== 0, 'B0 rejected');
assert(ex.set_rule(writeText('B3/S23')) === 0, 'set rule');

// Load RLE (Gosper gun), save it again, load the saved text.
const gun = 'x = 36, y = 9, rule = B3/S23\n24bo$22bobo$12b2o6b2o12b2o$11bo3bo4b2o12b2o$2o8bo5bo3b2o$2o8bo3bob2o4bobo$10bo5bo7bo$11bo3bo$12b2o!\n';
function load(text) {
  assert(ex.file_load_begin(0) === 0, 'load begin');
  assert(ex.file_load_feed(writeText(text)) === 0, 'load feed');
  assert(ex.file_load_end() === 0, 'load end');
}
load(gun);
assert(ex.file_load_commit() === 0, 'commit');
assert(ex.population() === 36n, `gun population ${ex.population()}`);
written = [];
assert(ex.file_save(1, 0) === 0, 'save');
const saved = written.map(unascii).join('');
assert(/24bo\$22bobo/.test(saved.replace(/\s/g, '')), 'saved RLE');
for (let i = 0; i < 15; ++i) assert(ex.step_inline(1) === 0, 'gun step');
assert(ex.population() > 36n, 'gun emits gliders');

// Editing: copy a region, paste it elsewhere, rotate, random fill.
ex.clear_universe();
load(gun);
assert(ex.file_load_commit() === 0, 'commit again');
const handle = ex.edit_copy(0n, 0n, 35n, 8n);
assert(handle > 0, 'copy');
assert(ex.root_bounds(handle) === 1, 'clip bounds');
assert(ex.edit_paste_root(handle, 100n, 0n, 0, 1n, 1n, 0n, 0n) === 0, 'paste');
assert(ex.population() === 72n, `pasted population ${ex.population()}`);
assert(ex.edit_turn(100n, 0n, 135n, 8n, 0) === 0, 'rotate');
[x0, y0, x1, y1] = rect();
assert(x1 - x0 === 8n && y1 - y0 === 35n, 'rotated rectangle');
assert(ex.population() === 72n, 'rotation keeps cells');
assert(ex.root_cells(handle) === 36, 'cell list');
ex.root_drop(handle);
ex.clear_universe();
assert(ex.edit_random_fill(-50n, -50n, 49n, 49n, 0x80000000, 42n, 5) === 0, 'soup');
const pop = ex.population();
assert(pop > 3000n && pop < 7000n, `soup density ${pop}`);
for (let i = 0; i < 10; ++i) assert(ex.step_inline(3) === 0, 'soup steps');

report(`wasm-smoke: ${importsMemory ? 'threaded' : 'single-threaded'} module OK (${readString(ex.get_rule())})`);
globalThis.testDone = true;
