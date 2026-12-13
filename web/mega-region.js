// The block of megacells built around the meta pattern (plan 7), as
// [x0, y0, x1, y1] (inclusive BigInts). It is kept apart from the engine so it
// can be checked on its own.
//
// Every side keeps at least MEGA_MARGIN OFF megacells from the pattern's
// bounding box. A side moves out as soon as the pattern needs it, but moves
// in only when more than MEGA_SLACK megacells beyond the margin are unused.
// The block therefore stands still around an oscillator (no side of the
// bounding box of the archive's small oscillators moves by more than 10
// cells) and still follows a spaceship instead of growing along its path.

export const MEGA_MARGIN = 2n;
export const MEGA_SLACK = 16n;

// `bounds` is the pattern's bounding box or null without live cells;
// `previous` is the block of the last build or null for a fresh one.
export function megaRegion(bounds, previous = null) {
  if (!bounds) return previous ?? [-MEGA_MARGIN, -MEGA_MARGIN, MEGA_MARGIN, MEGA_MARGIN];
  const need = [bounds.x0 - MEGA_MARGIN, bounds.y0 - MEGA_MARGIN, bounds.x1 + MEGA_MARGIN, bounds.y1 + MEGA_MARGIN];
  if (!previous) return need;
  const low = (n, p) => p > n ? n : p < n - MEGA_SLACK ? n - MEGA_SLACK : p;
  const high = (n, p) => p < n ? n : p > n + MEGA_SLACK ? n + MEGA_SLACK : p;
  return [low(need[0], previous[0]), low(need[1], previous[1]), high(need[2], previous[2]), high(need[3], previous[3])];
}
