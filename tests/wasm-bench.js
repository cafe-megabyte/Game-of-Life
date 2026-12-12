// WASM benchmark (`make bench`), single-threaded in the jsc shell: Hashlife
// on a soup at 2^k steps, and the raster engine on a torus. Threaded scaling
// is measured natively (tests/core-check.c --bench) and in the browser HUD.

const ascii = text => Uint8Array.from(text, c => c.charCodeAt(0));
const module = new WebAssembly.Module(moduleBytes);
const ex = new WebAssembly.Instance(module, {env: {host_write() {}}}).exports;
const memory = ex.memory;
const needed = Math.ceil(Number(ex.layout_bytes(20, 1)) / 65536) - memory.buffer.byteLength / 65536;
if (needed > 0) memory.grow(needed);
if (ex.engine_init(20, 1, 0) !== 0) throw new Error('engine_init');
const transfer = ex.transfer_address();
function setRule(rule) {
  const b = ascii(rule);
  new Uint8Array(memory.buffer, transfer, b.length).set(b);
  if (ex.set_rule(b.length) !== 0) throw new Error(`set_rule ${rule}`);
}
function soup(size, x0, y0) {
  ex.clear_universe();
  let s = 12345;
  for (let y = 0; y < size; ++y) for (let x = 0; x < size; ++x) {
    s ^= s << 13; s >>>= 0; s ^= s >>> 17; s ^= s << 5; s >>>= 0;
    if (s % 2) ex.set_cell(BigInt(x0 + x), BigInt(y0 + y), 1);
  }
}
function time(label, generations, f) {
  const t0 = Date.now();
  f();
  const ms = Math.max(1, Date.now() - t0);
  report(`  ${label}: ${ms} ms, ${Math.round(generations / ms * 1000).toLocaleString('en')} generations/s, population ${ex.population()}`);
}

report('wasm-bench (SIMD module, one thread):');
setRule('B3/S23');
soup(256, 0, 0);
time('Hashlife 256x256 soup, 8192 generations in steps of 2^0', 8192, () => { for (let i = 0; i < 8192; ++i) ex.step_inline(0); });
soup(256, 0, 0);
time('Hashlife 256x256 soup, 2^20 generations in steps of 2^10', 1 << 20, () => { for (let i = 0; i < 1024; ++i) ex.step_inline(10); });
setRule('B3/S23:T512,512');
soup(512, -256, -256);
time('Raster torus 512x512, 2048 generations in steps of 2^8', 2048, () => { for (let i = 0; i < 8; ++i) ex.step_inline(8); });
var testDone = true;
