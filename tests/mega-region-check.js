// Megacell block check (web/mega-region.js), run by `make check` in jsc: the
// block stands still around an oscillator, keeps its margin and follows a
// spaceship with a bounded trail.

function assert(condition, message) { if (!condition) throw new Error(`mega-region-check: ${message}`); }
function loadModule(path, names) {
  const source = readText(path).replace(/^import .*$/mg, '').replace(/^export (?=const|let|function|async|class)/mg, '');
  return new Function(`${source}\nreturn {${names.join(', ')}};`)();
}
const {megaRegion, MEGA_MARGIN, MEGA_SLACK} = loadModule('web/mega-region.js', ['megaRegion', 'MEGA_MARGIN', 'MEGA_SLACK']);
const box = (x0, y0, x1, y1) => ({x0: BigInt(x0), y0: BigInt(y0), x1: BigInt(x1), y1: BigInt(y1)});
const text = region => region.join(',');

// A blinker: the block holds both phases after one generation and then stays.
{
  const phases = [box(0, -1, 0, 1), box(-1, 0, 1, 0)];
  let region = megaRegion(phases[0]);
  assert(text(region) === '-2,-3,2,3', `fresh block ${text(region)}`);
  for (let g = 1; g <= 20; ++g) {
    region = megaRegion(phases[g % 2], region);
    assert(text(region) === '-3,-3,3,3', `blinker block at ${g}: ${text(region)}`);
  }
}

// A spaceship in each diagonal direction: the margin always holds, the trail
// is bounded and, after the first period, no side ever moves backwards.
for (const [dx, dy] of [[1, 1], [-1, 1], [1, -1], [-1, -1]]) {
  let region = null;
  for (let g = 0; g < 400; ++g) {
    const x = dx * (g >> 2), y = dy * (g >> 2), wobble = g & 1;
    const b = box(x, y, x + 2, y + 2 + wobble), next = megaRegion(b, region);
    const gaps = [b.x0 - next[0], b.y0 - next[1], next[2] - b.x1, next[3] - b.y1];
    assert(gaps.every(gap => gap >= MEGA_MARGIN && gap <= MEGA_MARGIN + MEGA_SLACK), `spaceship gaps ${gaps} at ${g}`);
    if (g >= 4) {
      assert((next[0] - region[0]) * BigInt(dx) >= 0n && (next[2] - region[2]) * BigInt(dx) >= 0n, `x side moved back at ${g}`);
      assert((next[1] - region[1]) * BigInt(dy) >= 0n && (next[3] - region[3]) * BigInt(dy) >= 0n, `y side moved back at ${g}`);
    }
    region = next;
  }
}

// No live cells: the block stays where it was, or starts at the origin.
assert(text(megaRegion(null)) === '-2,-2,2,2', 'empty fresh block');
assert(text(megaRegion(null, [5n, 5n, 12n, 12n])) === '5,5,12,12', 'block of a pattern that died');

report('mega-region-check: OK');
var testDone = true;
