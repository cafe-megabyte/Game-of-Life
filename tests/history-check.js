// History/undo check (web/history.js), run by `make check` in jsc against a
// mock engine whose universe is a plain number. Checks the Golly-style
// semantics (runs and edits on one undo stack, redo cut by edits, rewind
// within the segment) and that every held root is dropped again.

function assert(condition, message) { if (!condition) throw new Error(`history-check: ${message}`); }

// Loads an ES module's source as a script: imports are not needed here.
function loadModule(path, names) {
  const source = readText(path).replace(/^import .*$/mg, '').replace(/^export (?=const|let|function|async|class)/mg, '');
  return new Function(`${source}\nreturn {${names.join(', ')}};`)();
}
const {createHistory, KEYFRAME_BUDGET, UNDO_LIMIT} = loadModule('web/history.js', ['createHistory', 'KEYFRAME_BUDGET', 'UNDO_LIMIT']);

function mockEngine() {
  const held = new Map();
  let next = 1;
  const engine = {
    state: 0, gen: 0n, held,
    hold() { held.set(next, {state: engine.state, gen: engine.gen}); return next++; },
    drop(handle) {
      if (handle === 0) return;
      assert(held.delete(handle), `drop of a handle that is not held: ${handle}`);
    },
    restore(handle, gen) {
      const h = held.get(handle);
      assert(h, `restore of a handle that is not held: ${handle}`);
      assert(h.gen === gen, 'restore generation mismatch');
      engine.state = h.state; engine.gen = gen;
    },
    generation() { return engine.gen; },
    // A "run": the state is a function of the generation and the start state.
    step(history, n = 1) {
      for (let i = 0; i < n; ++i) { engine.gen += 1n; engine.state = engine.state * 31 + 1; history.record(); }
    },
  };
  return engine;
}

// Edits and runs on one stack.
{
  const e = mockEngine(), h = createHistory(e);
  h.reset();
  assert(!h.canUndo && !h.canRedo, 'fresh history is empty');
  assert(h.edit('draw', () => { e.state = 1; }), 'edit applied');
  e.step(h, 10);
  const afterRun = e.state;
  assert(h.undoLabel() === 'run' && h.g0 === 0n, 'pending run is the first undo');
  assert(h.undo() === 'run' && e.gen === 0n && e.state === 1, 'undo of the run returns to G0');
  assert(h.redo() === 'run' && e.gen === 10n && e.state === afterRun, 'redo of the run returns to its end');
  assert(h.undo() === 'run', 'undo run again');
  assert(h.undo() === 'draw' && e.state === 0, 'undo of the edit');
  assert(h.undo() === null && !h.canUndo, 'nothing more to undo');
  assert(h.redo() === 'draw' && e.state === 1, 'redo of the edit');
  // An edit after a run records the run first and cuts the redo stack.
  e.step(h, 5);
  assert(h.edit('clear', () => { e.state = 2; }), 'second edit');
  assert(!h.canRedo, 'an edit cuts redo');
  assert(h.undo() === 'clear' && e.gen === 5n, 'undo clear returns to the end of the run');
  assert(h.undo() === 'run' && e.gen === 0n && e.state === 1, 'then the run');
  // A refused edit leaves everything as it was.
  const before = e.held.size;
  assert(h.edit('noop', () => false) === false && e.held.size === before, 'refused edit holds nothing');
  h.reset();
  assert(e.held.size === 1, `after reset only the segment start is held, not ${e.held.size}`);
}

// Keyframes stay within the budget and rewind finds the nearest one.
{
  const e = mockEngine(), h = createHistory(e);
  h.reset();
  e.step(h, 5000);
  assert(h.keyframes <= KEYFRAME_BUDGET + 1, `keyframes ${h.keyframes} over budget`);
  assert(h.end === 5000n, 'the newest keyframe is kept');
  for (const target of [0n, 1n, 777n, 4999n, 5000n]) {
    const k = h.nearest(target);
    assert(k && k.gen <= target && k.gen >= 0n, `nearest(${target})`);
  }
  assert(h.nearest(-1n) === null, 'nothing before G0');
  const count = h.keyframes;
  h.shed();
  assert(h.keyframes < count && h.nearest(0n).gen === 0n, 'shedding keeps G0');
  assert(e.held.size === h.keyframes, `held ${e.held.size} != keyframes ${h.keyframes}`);
}

// The undo stack is bounded and releases what falls off.
{
  const e = mockEngine(), h = createHistory(e);
  h.reset();
  for (let i = 1; i <= UNDO_LIMIT + 50; ++i) h.edit('draw', () => { e.state = i; });
  let undone = 0;
  while (h.undo()) ++undone;
  assert(undone === UNDO_LIMIT, `undo depth ${undone}`);
  assert(e.state === 50, `oldest kept state ${e.state}`);
  // 1 segment start + 2 per entry on the redo stack.
  assert(e.held.size === 1 + 2 * UNDO_LIMIT, `held ${e.held.size}`);
  h.reset();
  assert(e.held.size === 1, 'reset releases everything');
}

// The run before an edit ends without the edit: redo goes there first.
{
  const e = mockEngine(), h = createHistory(e);
  h.reset();
  e.state = 5; e.gen = 5n;                       // a run
  h.edit('draw', () => { e.state = 100; });
  h.undo(); h.undo();
  assert(e.state === 0 && e.gen === 0n, 'back to the start');
  assert(h.redo() === 'run' && e.state === 5 && e.gen === 5n, `redo of the run gives ${e.state}`);
  assert(h.redo() === 'draw' && e.state === 100, `redo of the edit gives ${e.state}`);
  // An edit that changes nothing leaves the run and no extra handles.
  e.gen = 9n;
  const held = e.held.size;
  assert(h.edit('draw', () => false) === false && e.held.size === held && h.undoLabel() === 'run', 'edit without a change');
}

report('history-check: OK');
var testDone = true;
