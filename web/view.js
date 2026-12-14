// View geometry shared by the main thread and the render worker.
//
// Cell coordinates can reach 2^62 (plan 6.1), beyond double precision, so the
// view centre is an integer BigInt anchor plus a small floating offset. The
// offset is rebased into the anchor when it grows. Screen space is CSS pixels
// relative to the canvas centre; y grows downwards, like cell rows.
//
//   cell = anchor + offset + rotate(-angle) * screen / 2^zoom
//
// zoom is log2(pixels per cell): 0 means one cell per pixel, -10 means 1024
// cells per pixel.

export const MIN_ZOOM = -62;
export const MAX_ZOOM = 6;  // 64 px per cell

export const GRID_FULL = 12;  // device px per cell from which the grid lines show fully

// The zoom of a cleared universe: 8 px per cell, or more where the display
// needs it to show the grid lines fully (12 px without a Retina display).
export function defaultZoom(dpr) { return Math.max(3, Math.log2(GRID_FULL / dpr)); }

export function createView() {
  return {ax: 0n, ay: 0n, dx: 0, dy: 0, zoom: 3, angle: 0, width: 1, height: 1, dpr: 1};
}

export function cloneView(v) { return {...v}; }

// Moves whole cells from the floating offset into the anchor.
export function rebase(v) {
  if (Math.abs(v.dx) > 2 ** 24 || Math.abs(v.dy) > 2 ** 24) {
    const ix = Math.trunc(v.dx), iy = Math.trunc(v.dy);
    v.ax += BigInt(ix); v.ay += BigInt(iy);
    v.dx -= ix; v.dy -= iy;
  }
  return v;
}

export function scale(v) { return 2 ** v.zoom; }

// Screen point (CSS px from the canvas's top-left) -> cell offset from the anchor.
export function screenToOffset(v, sx, sy) {
  const px = sx - v.width / 2, py = sy - v.height / 2;
  const c = Math.cos(-v.angle), s = Math.sin(-v.angle), k = 1 / scale(v);
  return {x: v.dx + (px * c - py * s) * k, y: v.dy + (px * s + py * c) * k};
}

// Screen point -> absolute cell (BigInt, floored).
export function screenToCell(v, sx, sy) {
  const o = screenToOffset(v, sx, sy);
  return {x: v.ax + BigInt(Math.floor(o.x)), y: v.ay + BigInt(Math.floor(o.y))};
}

// Absolute cell -> screen point of the cell's top-left corner.
export function cellToScreen(v, cx, cy) {
  const ox = Number(cx - v.ax) - v.dx, oy = Number(cy - v.ay) - v.dy;
  const c = Math.cos(v.angle), s = Math.sin(v.angle), k = scale(v);
  return {x: v.width / 2 + (ox * c - oy * s) * k, y: v.height / 2 + (ox * s + oy * c) * k};
}

// Pans by a screen-space delta.
export function pan(v, dxScreen, dyScreen) {
  const c = Math.cos(-v.angle), s = Math.sin(-v.angle), k = 1 / scale(v);
  v.dx -= (dxScreen * c - dyScreen * s) * k;
  v.dy -= (dxScreen * s + dyScreen * c) * k;
  return rebase(v);
}

// Zooms by `factor` around a screen point, keeping that point fixed.
export function zoomAt(v, factor, sx, sy) {
  const before = screenToOffset(v, sx, sy);
  v.zoom = Math.max(MIN_ZOOM, Math.min(MAX_ZOOM, v.zoom + Math.log2(factor)));
  const after = screenToOffset(v, sx, sy);
  v.dx += before.x - after.x; v.dy += before.y - after.y;
  return rebase(v);
}

export function rotateAt(v, radians, sx, sy) {
  const before = screenToOffset(v, sx, sy);
  v.angle = normalizeAngle(v.angle + radians);
  const after = screenToOffset(v, sx, sy);
  v.dx += before.x - after.x; v.dy += before.y - after.y;
  return rebase(v);
}

export function normalizeAngle(a) {
  const t = 2 * Math.PI;
  a %= t;
  if (a > Math.PI) a -= t;
  if (a <= -Math.PI) a += t;
  return a;
}

// Centres the view on a cell rectangle [x0, x1] x [y0, y1] (BigInt, inclusive).
export function fit(v, x0, y0, x1, y1, margin = 0.1) {
  const w = Number(x1 - x0 + 1n), h = Number(y1 - y0 + 1n);
  // Centre = x0 + w/2, kept exact: anchor at x0 + floor(w/2).
  const hx = (x1 - x0 + 1n) / 2n, hy = (y1 - y0 + 1n) / 2n;
  v.ax = x0 + hx; v.ay = y0 + hy;
  v.dx = w / 2 - Number(hx); v.dy = h / 2 - Number(hy);
  const usable = 1 - 2 * margin;
  const zx = Math.log2(Math.max(1, v.width * usable) / w), zy = Math.log2(Math.max(1, v.height * usable) / h);
  v.zoom = Math.max(MIN_ZOOM, Math.min(MAX_ZOOM, Math.min(zx, zy)));
  return v;
}

// The rectangle of samples the renderer needs: the rotated screen's bounding
// box in cells, at zoom z (each sample 2^z x 2^z cells), with a margin so
// small pans need no new extraction. Picks the smallest z whose sample count
// fits `capacity`.
export function extractionRequest(v, capacity, marginFraction = 0.25) {
  const c = Math.abs(Math.cos(v.angle)), s = Math.abs(Math.sin(v.angle));
  const k = 1 / scale(v);
  const halfW = (v.width * c + v.height * s) / 2 * k, halfH = (v.width * s + v.height * c) / 2 * k;
  const mx = halfW * (1 + marginFraction), my = halfH * (1 + marginFraction);
  // Device pixels per cell decide the base sample size.
  const cellsPerDevicePixel = k / v.dpr;
  let z = Math.max(0, Math.ceil(Math.log2(cellsPerDevicePixel) - 1e-9));
  for (;;) {
    const size = 2 ** z;
    const w = Math.ceil(2 * mx / size) + 2, h = Math.ceil(2 * my / size) + 2;
    if (w * h <= capacity || z >= 62) {
      const x0 = v.ax + BigInt(Math.floor(v.dx - mx)), y0 = v.ay + BigInt(Math.floor(v.dy - my));
      const zb = BigInt(z);
      return {z, sx0: x0 >> zb, sy0: y0 >> zb, width: Math.min(w, 16384), height: Math.min(h, 16384)};
    }
    ++z;
  }
}

// Does an extracted rectangle still cover the visible screen?
export function covers(v, r) {
  if (!r) return false;
  const c = Math.abs(Math.cos(v.angle)), s = Math.abs(Math.sin(v.angle));
  const k = 1 / scale(v);
  const halfW = (v.width * c + v.height * s) / 2 * k, halfH = (v.width * s + v.height * c) / 2 * k;
  const size = 2 ** r.z;
  const left = Number((r.sx0 << BigInt(r.z)) - v.ax), top = Number((r.sy0 << BigInt(r.z)) - v.ay);
  return v.dx - halfW >= left && v.dy - halfH >= top &&
    v.dx + halfW <= left + r.width * size && v.dy + halfH <= top + r.height * size;
}
