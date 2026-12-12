// Pointer, wheel, gesture and overlay handling (plan 9.1, 9.3, 10).
//
// Tool modes: move, draw, select, line and rect. One finger (or the left
// mouse button) acts according to the active tool; two fingers always pan
// and zoom; a long press or a right click opens the context menu; the middle
// button, or the left button with Space held, always pans.
//
// The overlay canvas draws the selection, the paste preview and the cells of
// a stroke in progress; the render worker draws the universe underneath.
import {screenToCell, screenToOffset, cellToScreen, pan, zoomAt, rotateAt} from './view.js';

const LONG_PRESS_MS = 520, TAP_SLOP = 8;

export function createInteraction({host, overlay, view, changed, getTool, engine, onContextMenu, onEdit, onPasteDone}) {
  const ctx = overlay.getContext('2d');
  const pointers = new Map();
  let gesture = null;          // {kind: 'pan' | 'pinch' | 'tool', ...}
  let selection = null;        // {x0, y0, x1, y1} BigInt, inclusive
  let stroke = null;           // {kind, cells: Map, value, start, end}
  let paste = null;            // {info, x, y, mode}
  let grid = null;             // bounded grid {x0, y0, x1, y1} (cells, end exclusive), or null
  let spaceHeld = false, longPress = 0, overlayQueued = false;
  let colors = {selection: 'rgba(36,99,235,.16)', edge: '#2463eb', preview: 'rgba(36,99,235,.55)', alive: '#000'};

  // ---- Overlay -------------------------------------------------------------------------

  function cellQuad(x0, y0, x1, y1) {
    return [cellToScreen(view, x0, y0), cellToScreen(view, x1 + 1n, y0), cellToScreen(view, x1 + 1n, y1 + 1n), cellToScreen(view, x0, y1 + 1n)];
  }
  function polygon(points) {
    ctx.beginPath();
    points.forEach((p, i) => i ? ctx.lineTo(p.x, p.y) : ctx.moveTo(p.x, p.y));
    ctx.closePath();
  }
  function redrawOverlay() {
    overlayQueued = false;
    const dpr = view.dpr;
    const w = Math.round(view.width * dpr), h = Math.round(view.height * dpr);
    if (overlay.width !== w || overlay.height !== h) { overlay.width = w; overlay.height = h; }
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, view.width, view.height);
    if (grid) {
      polygon(cellQuad(grid.x0, grid.y0, grid.x1 - 1n, grid.y1 - 1n));
      ctx.strokeStyle = colors.edge; ctx.lineWidth = 1.5; ctx.stroke();
    }
    if (selection) {
      polygon(cellQuad(selection.x0, selection.y0, selection.x1, selection.y1));
      ctx.fillStyle = colors.selection; ctx.fill();
      ctx.strokeStyle = colors.edge; ctx.lineWidth = 1.5; ctx.setLineDash([5, 4]); ctx.stroke(); ctx.setLineDash([]);
    }
    if (stroke) {
      // Stroke cells relative to the anchor, as small numbers.
      const list = [];
      for (const [, c] of stroke.cells) if (list.length < 50000) list.push([Number(c.x - view.ax) - view.dx, Number(c.y - view.ay) - view.dy, c.v]);
      const alive = list.filter(c => c[2]), dead = list.filter(c => !c[2]);
      drawRelative(alive, colors.preview);
      drawRelative(dead, colors.dead ?? 'rgba(128,128,128,.6)');
      if (stroke.kind === 'rect' && stroke.end) {
        const r = order(stroke.start, stroke.end);
        polygon(cellQuad(r.x0, r.y0, r.x1, r.y1));
        ctx.strokeStyle = colors.edge; ctx.lineWidth = 1; ctx.stroke();
      }
    }
    if (paste && paste.x !== undefined) {
      const {info} = paste;
      polygon(cellQuad(paste.x, paste.y, paste.x + info.width - 1n, paste.y + info.height - 1n));
      ctx.strokeStyle = colors.edge; ctx.lineWidth = 1.5; ctx.setLineDash([3, 3]); ctx.stroke(); ctx.setLineDash([]);
      if (info.cells && 2 ** view.zoom >= 0.5) {
        const ox = Number(paste.x - view.ax) - view.dx, oy = Number(paste.y - view.ay) - view.dy;
        const list = [];
        for (let i = 0; i < info.cells.length && i < 400000; i += 2) list.push([ox + info.cells[i], oy + info.cells[i + 1]]);
        drawRelative(list, colors.preview);
      } else { ctx.fillStyle = colors.selection; ctx.fill(); }
    }
  }
  // Cells given as offsets from the view anchor (floats; small near the view).
  function drawRelative(list, color) {
    if (!list.length) return;
    const size = 2 ** view.zoom, s = Math.max(size, 1);
    ctx.save();
    ctx.translate(view.width / 2, view.height / 2);
    ctx.rotate(view.angle);
    ctx.fillStyle = color;
    for (const [x, y] of list) ctx.fillRect(x * size, y * size, s, s);
    ctx.restore();
  }
  function queueOverlay() {
    if (overlayQueued) return;
    overlayQueued = true;
    requestAnimationFrame(redrawOverlay);
  }

  // ---- Helpers ----------------------------------------------------------------------------

  function local(event) {
    const r = overlay.getBoundingClientRect();
    return {x: event.clientX - r.left, y: event.clientY - r.top};
  }
  function order(a, b) {
    return {x0: a.x < b.x ? a.x : b.x, y0: a.y < b.y ? a.y : b.y, x1: a.x < b.x ? b.x : a.x, y1: a.y < b.y ? b.y : a.y};
  }
  function addCell(c, v) { stroke.cells.set(`${c.x},${c.y}`, {x: c.x, y: c.y, v}); }
  // Cells on the line from a to b (BigInt cells; the span is screen-sized).
  function line(a, b, visit) {
    let x = 0, y = 0;
    const tx = Number(b.x - a.x), ty = Number(b.y - a.y);
    const dx = Math.abs(tx), dy = -Math.abs(ty), sx = tx < 0 ? -1 : 1, sy = ty < 0 ? -1 : 1;
    let err = dx + dy;
    for (let guard = 0; guard < 1e6; ++guard) {
      visit({x: a.x + BigInt(x), y: a.y + BigInt(y)});
      if (x === tx && y === ty) break;
      const e2 = 2 * err;
      if (e2 >= dy) { err += dy; x += sx; }
      if (e2 <= dx) { err += dx; y += sy; }
    }
  }
  function rectCells(a, b, visit) {
    const r = order(a, b);
    const w = Number(r.x1 - r.x0), h = Number(r.y1 - r.y0);
    if (w > 4096 || h > 4096) return;
    for (let i = 0; i <= w; ++i) { visit({x: r.x0 + BigInt(i), y: r.y0}); visit({x: r.x0 + BigInt(i), y: r.y1}); }
    for (let j = 0; j <= h; ++j) { visit({x: r.x0, y: r.y0 + BigInt(j)}); visit({x: r.x1, y: r.y0 + BigInt(j)}); }
  }
  function commitStroke() {
    const s = stroke;
    stroke = null;
    queueOverlay();
    if (!s || !s.cells.size) return;
    const flat = [];
    for (const c of s.cells.values()) flat.push(c.x, c.y, c.v);
    onEdit(s.kind === 'draw' ? (s.cells.size === 1 ? 'toggle' : 'draw') : s.kind, flat);
  }
  function cancelLongPress() { clearTimeout(longPress); longPress = 0; }
  // The paste preview is centred on the pointer.
  function placePaste(cell) {
    paste.x = cell.x - paste.info.width / 2n;
    paste.y = cell.y - paste.info.height / 2n;
    queueOverlay();
  }

  // ---- Pointer events ----------------------------------------------------------------------

  function pinchState() {
    const [a, b] = [...pointers.values()];
    return {cx: (a.x + b.x) / 2, cy: (a.y + b.y) / 2, d: Math.hypot(a.x - b.x, a.y - b.y) || 1};
  }

  async function onDown(event) {
    if (event.button === 2) return;  // context menu event handles it
    overlay.setPointerCapture(event.pointerId);
    const p = local(event);
    pointers.set(event.pointerId, {...p, startX: p.x, startY: p.y, type: event.pointerType});
    host.focus({preventScroll: true});
    if (pointers.size === 2) {
      // A second finger: switch to pinch; drop an unfinished stroke.
      cancelLongPress();
      stroke = null; queueOverlay();
      gesture = {kind: 'pinch', ...pinchState()};
      return;
    }
    if (pointers.size > 2) return;
    const tool = getTool();
    if (event.button === 1 || spaceHeld || (tool === 'move' && !paste)) {
      gesture = {kind: 'pan', x: p.x, y: p.y};
      host.classList.add('dragging');
    } else gesture = {kind: 'tool', tool, moved: false};
    if (event.pointerType === 'touch') {
      longPress = setTimeout(() => {
        longPress = 0;
        if (!gesture || pointers.size !== 1) return;
        const q = pointers.get(event.pointerId);
        if (q && Math.hypot(q.x - q.startX, q.y - q.startY) < TAP_SLOP) {
          stroke = null; gesture = null; queueOverlay();
          onContextMenu(q.x, q.y, screenToCell(view, q.x, q.y));
        }
      }, LONG_PRESS_MS);
    }
    if (gesture.kind !== 'tool') return;
    const cell = screenToCell(view, p.x, p.y);
    if (paste) { placePaste(cell); return; }
    if (tool === 'draw') {
      stroke = {kind: 'draw', cells: new Map(), value: 1, last: cell};
      const token = stroke;
      const current = await engine.getCell(cell.x, cell.y);
      if (stroke !== token) return;
      stroke.value = current ? 0 : 1;
      addCell(cell, stroke.value);
      queueOverlay();
    } else if (tool === 'line' || tool === 'rect') {
      stroke = {kind: tool, cells: new Map(), value: 1, start: cell, end: cell};
      addCell(cell, 1);
      queueOverlay();
    } else if (tool === 'select') {
      gesture.anchor = cell;
      gesture.previous = selection;
    }
  }

  function onMove(event) {
    const known = pointers.get(event.pointerId);
    const p = local(event);
    if (!known) {
      if (paste && event.pointerType === 'mouse') placePaste(screenToCell(view, p.x, p.y));
      return;
    }
    const last = {x: known.x, y: known.y};
    known.x = p.x; known.y = p.y;
    if (Math.hypot(p.x - known.startX, p.y - known.startY) >= TAP_SLOP) cancelLongPress();
    if (!gesture) return;
    if (gesture.kind === 'pinch' && pointers.size >= 2) {
      const s = pinchState();
      pan(view, s.cx - gesture.cx, s.cy - gesture.cy);
      zoomAt(view, s.d / gesture.d, s.cx, s.cy);
      Object.assign(gesture, s);
      changed();
      return;
    }
    if (gesture.kind === 'pan') { pan(view, p.x - last.x, p.y - last.y); changed(); return; }
    // Tool drag.
    if (Math.hypot(p.x - known.startX, p.y - known.startY) >= TAP_SLOP) gesture.moved = true;
    const cell = screenToCell(view, p.x, p.y);
    if (paste) { placePaste(cell); return; }
    if (!stroke && gesture.tool !== 'select') return;
    if (gesture.tool === 'draw' && stroke) {
      line(stroke.last, cell, c => addCell(c, stroke.value));
      stroke.last = cell;
    } else if (gesture.tool === 'line' && stroke) {
      stroke.cells.clear(); stroke.end = cell;
      line(stroke.start, cell, c => addCell(c, 1));
    } else if (gesture.tool === 'rect' && stroke) {
      stroke.cells.clear(); stroke.end = cell;
      rectCells(stroke.start, cell, c => addCell(c, 1));
    } else if (gesture.tool === 'select' && gesture.moved && gesture.anchor) {
      selection = order(gesture.anchor, cell);
    }
    queueOverlay();
  }

  function onUp(event) {
    const known = pointers.get(event.pointerId);
    pointers.delete(event.pointerId);
    cancelLongPress();
    host.classList.remove('dragging');
    if (!known || !gesture) { if (!pointers.size) gesture = null; return; }
    if (gesture.kind === 'pinch') {
      if (pointers.size < 2) gesture = pointers.size === 1 ? {kind: 'pan', ...[...pointers.values()][0]} : null;
      return;
    }
    const g = gesture;
    gesture = null;
    if (g.kind !== 'tool' || event.type === 'pointercancel') { if (stroke) { stroke = null; queueOverlay(); } return; }
    if (paste) {
      const p = local(event);
      placePaste(screenToCell(view, p.x, p.y));
      const at = {x: paste.x, y: paste.y};
      const done = paste;
      paste = null;
      host.classList.remove('pasting');
      queueOverlay();
      onPasteDone(done, at);
      return;
    }
    if (g.tool === 'select') {
      if (!g.moved) selection = null;
      queueOverlay();
      return;
    }
    commitStroke();
  }

  function onWheel(event) {
    event.preventDefault();
    const p = local(event);
    if (event.altKey) rotateAt(view, event.deltaY * 0.004, p.x, p.y);
    else if (event.ctrlKey || event.metaKey) zoomAt(view, Math.exp(-event.deltaY * 0.01), p.x, p.y);
    else if (event.deltaMode === 0 && event.deltaX !== 0) pan(view, -event.deltaX, -event.deltaY);
    else {
      const unit = event.deltaMode === 1 ? 33 : event.deltaMode === 2 ? 400 : 1;
      zoomAt(view, Math.exp(-event.deltaY * unit * 0.002), p.x, p.y);
    }
    changed();
  }

  // Safari trackpad gestures (pinch and rotate).
  let safari = null;
  function onGestureStart(event) { event.preventDefault(); safari = {scale: 1, rotation: 0}; }
  function onGestureChange(event) {
    event.preventDefault();
    if (!safari) return;
    const p = local(event);
    zoomAt(view, event.scale / safari.scale, p.x, p.y);
    rotateAt(view, (event.rotation - safari.rotation) * Math.PI / 180, p.x, p.y);
    safari = {scale: event.scale, rotation: event.rotation};
    changed();
  }
  function onGestureEnd(event) { event.preventDefault(); safari = null; }

  function onContext(event) {
    event.preventDefault();
    const p = local(event);
    onContextMenu(p.x, p.y, screenToCell(view, p.x, p.y));
  }

  function onKey(event) {
    if (event.key === ' ' || event.code === 'Space') spaceHeld = event.type === 'keydown';
  }

  overlay.addEventListener('pointerdown', onDown);
  overlay.addEventListener('pointermove', onMove);
  overlay.addEventListener('pointerup', onUp);
  overlay.addEventListener('pointercancel', onUp);
  overlay.addEventListener('wheel', onWheel, {passive: false});
  overlay.addEventListener('contextmenu', onContext);
  overlay.addEventListener('gesturestart', onGestureStart);
  overlay.addEventListener('gesturechange', onGestureChange);
  overlay.addEventListener('gestureend', onGestureEnd);
  window.addEventListener('keydown', onKey);
  window.addEventListener('keyup', onKey);

  return {
    redraw: queueOverlay,
    setColors(c) { colors = c; queueOverlay(); },
    setGrid(g) {
      const same = g && grid && g.x0 === grid.x0 && g.y0 === grid.y0 && g.x1 === grid.x1 && g.y1 === grid.y1;
      if (same || (!g && !grid)) return;
      grid = g; queueOverlay();
    },
    get selection() { return selection; },
    set selection(r) { selection = r; queueOverlay(); },
    get busy() { return !!gesture || !!stroke; },
    get pasting() { return !!paste; },
    startPaste(info, mode) {
      // Starts at the view centre until the pointer moves.
      const centre = screenToCell(view, view.width / 2, view.height / 2);
      paste = {info, mode, x: centre.x - info.width / 2n, y: centre.y - info.height / 2n};
      host.classList.add('pasting');
      queueOverlay();
    },
    cancel() {
      const any = !!(paste || stroke);
      paste = null; stroke = null; gesture = null;
      host.classList.remove('pasting');
      queueOverlay();
      return any;
    },
    cellAtScreen(x, y) { return screenToCell(view, x, y); },
    offsetAtScreen(x, y) { return screenToOffset(view, x, y); },
    dispose() {
      cancelLongPress();
      window.removeEventListener('keydown', onKey);
      window.removeEventListener('keyup', onKey);
    },
  };
}
