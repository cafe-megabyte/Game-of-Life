// History and undo (plan 6.2, the Golly model), independent of the engine
// so it can be checked on its own. The engine interface:
//
//   hold() -> handle          keep the current universe alive
//   drop(handle)              release a held root
//   restore(handle, gen)      make a held root the universe again
//   generation() -> BigInt    current generation
//
// A run segment starts at the last edit or load (generation G0). While it
// runs, keyframes are recorded and thinned to a budget; rewind and scrub
// work within the segment, back to G0 but not earlier. The undo stack holds
// edits and runs; undoing a run returns to G0.

export const KEYFRAME_BUDGET = 192;
export const UNDO_LIMIT = 200;

export function createHistory(engine) {
  let segment = null;          // {start: {handle, gen}, keys: [{handle, gen}]}
  const undo = [], redo = [];

  function release(entry) {
    if (!entry) return;
    engine.drop(entry.before.handle);
    engine.drop(entry.after.handle);
  }
  function clearSegment() {
    if (!segment) return;
    engine.drop(segment.start.handle);
    for (const k of segment.keys) engine.drop(k.handle);
    segment = null;
  }
  function startSegment() {
    clearSegment();
    const gen = engine.generation();
    segment = {start: {handle: engine.hold(), gen}, keys: []};
  }
  function current() { return engine.generation(); }

  // A run since G0 becomes an undo entry; the segment start's handle moves
  // into it (handle 0 is never held).
  function runEntry(after) {
    const entry = {label: 'run', run: true, before: segment.start, after};
    segment.start = {handle: 0, gen: entry.before.gen};
    return entry;
  }
  function takeRun() {
    if (!segment || current() === segment.start.gen) return null;
    return runEntry({handle: engine.hold(), gen: current()});
  }

  // Thinning keeps the start of the segment dense enough and halves the
  // density everywhere once the budget is exceeded.
  function thin() {
    if (segment.keys.length <= KEYFRAME_BUDGET) return;
    const kept = [];
    segment.keys.forEach((k, i) => {
      if (i % 2 === 1 || i === segment.keys.length - 1) kept.push(k); else engine.drop(k.handle);
    });
    segment.keys = kept;
  }

  return {
    // After a load or a reset: a fresh segment and an empty history.
    reset() {
      clearSegment();
      for (const e of undo.splice(0)) release(e);
      for (const e of redo.splice(0)) release(e);
      startSegment();
    },
    get g0() { return segment?.start.gen ?? 0n; },
    get end() { return segment?.keys.at(-1)?.gen ?? segment?.start.gen ?? 0n; },
    get canUndo() { return undo.length > 0 || (segment && current() !== segment.start.gen); },
    get canRedo() { return redo.length > 0; },
    get keyframes() { return segment ? segment.keys.length + 1 : 0; },
    undoLabel() { return segment && current() !== segment.start.gen ? 'run' : undo.at(-1)?.label ?? null; },
    redoLabel() { return redo.at(-1)?.label ?? null; },

    // Called after every step of a run.
    record() {
      if (!segment) startSegment();
      const gen = current();
      const last = segment.keys.at(-1)?.gen ?? segment.start.gen;
      if (gen <= last) return;
      segment.keys.push({handle: engine.hold(), gen});
      thin();
    },
    // Drops keyframes under memory pressure (keeps G0).
    shed() {
      if (!segment) return;
      const keep = segment.keys.filter((_, i) => i % 2 === 1);
      segment.keys.filter((_, i) => i % 2 === 0).forEach(k => engine.drop(k.handle));
      segment.keys = keep;
    },
    // The nearest held state at or before `gen` within the segment, so the
    // caller can restore it and step forward exactly. Null before G0.
    nearest(gen) {
      if (!segment || gen < segment.start.gen) return null;
      let best = segment.start;
      for (const k of segment.keys) if (k.gen <= gen && k.gen > best.gen) best = k;
      return best;
    },

    // Every edit: pauses first (the caller), records the pending run, then
    // the edit itself; the edit starts a new segment and cuts the future.
    edit(label, apply) {
      if (!segment) startSegment();
      // The run ends before the edit, so its end is held before it too.
      const before = {handle: engine.hold(), gen: current()};
      const runEnd = before.gen === segment.start.gen ? null : {handle: engine.hold(), gen: before.gen};
      if (apply() === false) {
        engine.drop(before.handle);
        if (runEnd) engine.drop(runEnd.handle);
        return false;
      }
      if (runEnd) undo.push(runEntry(runEnd));
      undo.push({label, before, after: {handle: engine.hold(), gen: current()}});
      while (undo.length > UNDO_LIMIT) release(undo.shift());
      for (const e of redo.splice(0)) release(e);
      startSegment();
      return true;
    },

    undo() {
      const run = takeRun();
      if (run) {
        // Undo the run: back to G0; redo goes forward to where it ended.
        engine.restore(run.before.handle, run.before.gen);
        redo.push(run);
        startSegment();
        return 'run';
      }
      const entry = undo.pop();
      if (!entry) return null;
      engine.restore(entry.before.handle, entry.before.gen);
      redo.push(entry);
      startSegment();
      return entry.label;
    },

    redo() {
      const entry = redo.pop();
      if (!entry) return null;
      engine.restore(entry.after.handle, entry.after.gen);
      undo.push(entry);
      startSegment();
      return entry.label;
    },
  };
}
