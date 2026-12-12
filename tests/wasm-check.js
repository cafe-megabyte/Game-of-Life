// WASM engine check, run by `make check` in the system JavaScriptCore shell
// for both engine variants (the prelude defines moduleBytes). The engine runs
// single-threaded here (jsc has no workers); the threaded scheduler itself is
// covered natively by tests/core-check.c.
//
// Hashlife steps of mixed sizes are compared against a naive reference, for
// Life and HighLife, and once with a deliberately small node table so that
// the garbage collector runs between steps.

function assert(condition, message) { if (!condition) throw new Error(`wasm-check: ${message}`); }
const ascii = text => Uint8Array.from(text, c => c.charCodeAt(0));

function instantiate(tableLog2) {
  const module = new WebAssembly.Module(moduleBytes);
  const importsMemory = WebAssembly.Module.imports(module).some(i => i.kind === 'memory');
  const env = {host_write() {}};
  let memory, ex;
  if (importsMemory) {
    const probe = new WebAssembly.Memory({initial: 64, maximum: 64, shared: true});
    const probeEx = new WebAssembly.Instance(module, {env: {memory: probe, ...env}}).exports;
    const pages = Math.ceil(Number(probeEx.layout_bytes(tableLog2, 1)) / 65536);
    memory = new WebAssembly.Memory({initial: pages, maximum: pages, shared: true});
    ex = new WebAssembly.Instance(module, {env: {memory, ...env}}).exports;
    ex.init_memory();
  } else {
    ex = new WebAssembly.Instance(module, {env}).exports;
    memory = ex.memory;
    const needed = Math.ceil(Number(ex.layout_bytes(tableLog2, 1)) / 65536) - memory.buffer.byteLength / 65536;
    if (needed > 0) memory.grow(needed);
  }
  assert(ex.engine_init(tableLog2, 1, 0) === 0, 'engine_init');
  const transfer = ex.transfer_address();
  const setRule = rule => {
    const b = ascii(rule);
    new Uint8Array(memory.buffer, transfer, b.length).set(b);
    assert(ex.set_rule(b.length) === 0, `set_rule ${rule}`);
  };
  return {ex, setRule, heap: () => memory.buffer};
}

// Deterministic soup (xorshift32), cells as "x,y" keys.
function soup(size, seed) {
  let s = seed >>> 0 || 1;
  const cells = new Set();
  for (let y = 0; y < size; ++y) for (let x = 0; x < size; ++x) {
    s ^= s << 13; s >>>= 0; s ^= s >>> 17; s ^= s << 5; s >>>= 0;
    if (s % 100 < 37) cells.add(`${x},${y}`);
  }
  return cells;
}

function parseRule(rule) {
  const m = /^B(\d*)\/S(\d*)(?::([TP])(\d+),(\d+))?$/.exec(rule);
  const parsed = {born: new Set([...m[1]].map(Number)), survive: new Set([...m[2]].map(Number))};
  if (m[3]) {
    // Golly's bounded grids: W x H with the top-left cell at (-floor(W/2), -floor(H/2)).
    const w = Number(m[4]), h = Number(m[5]);
    parsed.grid = {torus: m[3] === 'T', x0: -Math.floor(w / 2), y0: -Math.floor(h / 2), w, h};
  }
  return parsed;
}

function naiveStep(cells, {born, survive, grid}) {
  const counts = new Map();
  const mod = (v, n) => ((v % n) + n) % n;
  for (const key of cells) {
    const [x, y] = key.split(',').map(Number);
    for (let dy = -1; dy <= 1; ++dy) for (let dx = -1; dx <= 1; ++dx) {
      if (!dx && !dy) continue;
      let nx = x + dx, ny = y + dy;
      if (grid) {
        if (grid.torus) { nx = grid.x0 + mod(nx - grid.x0, grid.w); ny = grid.y0 + mod(ny - grid.y0, grid.h); }
        else if (nx < grid.x0 || ny < grid.y0 || nx >= grid.x0 + grid.w || ny >= grid.y0 + grid.h) continue;
      }
      const k = `${nx},${ny}`;
      counts.set(k, (counts.get(k) ?? 0) + 1);
    }
  }
  const next = new Set();
  for (const [k, n] of counts) if (cells.has(k) ? survive.has(n) : born.has(n)) next.add(k);
  return next;
}

function compare({ex}, cells, label) {
  assert(ex.population() === BigInt(cells.size), `${label}: population ${ex.population()} != ${cells.size}`);
  for (const key of cells) {
    const [x, y] = key.split(',').map(Number);
    assert(ex.get_cell(BigInt(x), BigInt(y)) === 1, `${label}: cell ${key} missing`);
  }
}

function run({tableLog2, rule, size, seed, exponents}) {
  const engine = instantiate(tableLog2);
  const {ex} = engine;
  engine.setRule(rule);
  const parsed = parseRule(rule);
  let cells = soup(size, seed);
  if (parsed.grid) {
    // Soup cells relative to the grid's top-left corner.
    cells = new Set([...cells].map(k => { const [x, y] = k.split(',').map(Number); return `${x + parsed.grid.x0},${y + parsed.grid.y0}`; }));
  }
  for (const key of cells) {
    const [x, y] = key.split(',').map(Number);
    assert(ex.set_cell(BigInt(x), BigInt(y), 1) === 0, 'set_cell');
  }
  compare(engine, cells, `${rule} start`);
  let generation = 0n;
  for (const k of exponents) {
    assert(ex.step_inline(k) === 0, `${rule}: step 2^${k} failed`);
    for (let i = 0; i < 2 ** k; ++i) cells = naiveStep(cells, parsed);
    generation += 1n << BigInt(k);
    assert(ex.generation() === generation, `${rule}: generation ${ex.generation()} != ${generation}`);
    compare(engine, cells, `${rule} generation ${generation}`);
  }
  return ex;
}

run({tableLog2: 16, rule: 'B3/S23', size: 40, seed: 7, exponents: [0, 0, 1, 2, 0, 3, 4, 1, 5, 2, 6]});
run({tableLog2: 16, rule: 'B36/S23', size: 32, seed: 11, exponents: [0, 1, 2, 3, 4, 0, 5]});
run({tableLog2: 16, rule: 'B3/S23:T50,40', size: 40, seed: 5, exponents: [0, 1, 2, 3, 0, 4, 5]});
run({tableLog2: 16, rule: 'B3/S23:P45,45', size: 45, seed: 9, exponents: [0, 2, 3, 1, 4, 5]});
const small = run({tableLog2: 12, rule: 'B3/S23', size: 24, seed: 3, exponents: Array(40).fill(0).concat([3, 3, 3, 3, 4, 4])});
assert(small.gc_count() > 0, 'the small table should have needed a garbage collection');

// Megacell exports (plan 7): template, megafying a blinker, reading it back.
// The megatick itself is checked natively (tests/core-check.c).
function checkMegacells(path, displayPath) {
  const engine = instantiate(22);
  const {ex} = engine;
  const transfer = ex.transfer_address();
  const heap = engine.heap;
  const hold = file => {
    const bytes = ascii(readText(file));
    assert(ex.file_load_begin(1) === 0, 'megacell: load begin');
    for (let at = 0; at < bytes.length; at += 1 << 20) {
      const part = bytes.subarray(at, Math.min(bytes.length, at + (1 << 20)));
      new Uint8Array(heap(), transfer, part.length).set(part);
      assert(ex.file_load_feed(part.length) === 0, 'megacell: load feed');
    }
    assert(ex.file_load_end() === 0, 'megacell: load end');
    return ex.file_load_hold();
  };
  const template = hold(path);
  assert(template && ex.mega_template(template) === 0 && ex.mega_has_template(), 'megacell: template landmarks');
  ex.root_drop(template);
  const display = hold(displayPath);
  assert(display && ex.mega_display(display) === 0 && ex.mega_has_display(), 'megacell: display landmarks');
  ex.root_drop(display);
  const writeRule = rule => { const b = ascii(rule); new Uint8Array(heap(), transfer, b.length).set(b); return b.length; };
  assert(ex.mega_check_rule(writeRule('B3/S23:T64,64')) === 13, 'megacell: a torus is refused');
  assert(ex.mega_check_rule(writeRule('B36/S23')) === 0, 'megacell: HighLife is accepted');
  for (const [x, y] of [[0, -1], [0, 0], [0, 1]]) assert(ex.set_cell(BigInt(x), BigInt(y), 1) === 0, 'megacell: set_cell');
  const meta = ex.root_hold();
  assert(ex.mega_build_universe(meta, writeRule('B3/S23'), -3n, -3n, 3n, 3n) === 0, 'megacell: build');
  ex.root_drop(meta);
  // 7 x 7 copies of the 205,145-cell template plus the boats, three of them with the diamond fill.
  assert(ex.population() > 49n * 195000n + 3n * 250000n, `megacell: megafied population ${ex.population()}`);
  assert(ex.get_cell(0n + 19683n + 1n, 32768n * -1n + 27364n) === 1, 'megacell: state boat of megacell (0, -1)');
  const shown = ex.mega_read_root(0, 1);
  assert(shown && ex.root_population(shown) === 3n, 'megacell: the diamonds show the blinker');
  ex.root_drop(shown);
  const back = ex.mega_read_root(0, 0);
  assert(back && ex.root_population(back) === 3n, 'megacell: readback population');
  assert(ex.root_restore(back, 0n) === 0, 'megacell: restore readback');
  for (const [x, y] of [[0, -1], [0, 0], [0, 1]]) assert(ex.get_cell(BigInt(x), BigInt(y)) === 1, `megacell: readback cell ${x},${y}`);
  ex.root_drop(back);
}
const megacellPaths = typeof arguments !== 'undefined' ? [arguments[0], arguments[1]] : [];
assert(megacellPaths[0] && megacellPaths[1], 'the megacell template or display path is missing');
checkMegacells(...megacellPaths);

report(`wasm-check: ${WebAssembly.Module.imports(new WebAssembly.Module(moduleBytes)).some(i => i.kind === 'memory') ? 'threaded' : 'single-threaded'} module OK (small table: ${small.gc_count()} collections)`);
var testDone = true;
