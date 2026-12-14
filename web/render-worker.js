// Render worker (plan 5.2, 6.4): owns the OffscreenCanvas and the only
// GPUDevice (WebGPU, falling back to WebGL2). The shader scales and rotates
// the last extracted samples right away, while a new extraction for the
// current view catches up asynchronously (Mandelbrot's preview principle).
import {extractionRequest, covers, cloneView, GRID_FULL} from './view.js';

let canvas, port, memory = null, viewCapacity = 1 << 20, maxTexture = 8192;
let view = null, palette = null, rect = null, metaRect = null, revision = 0, rectRevision = -1;
let backend = null, dirty = true, waiting = false, requestId = 0;
let showGrid = true;

const WGSL = /* wgsl */`
struct U {
  viewport: vec2f, scale: f32, sampleSize: f32,
  rot: vec2f, origin: vec2f,
  frac: vec2f, texSize: vec2f,
  dead: vec4f, alive: vec4f, grid: vec4f,
  gridAlpha: f32, densityFloor: f32, metaSampleSize: f32, metaBlend: f32,
  metaOrigin: vec2f, metaTexSize: vec2f,
};
@group(0) @binding(0) var<uniform> u: U;
@group(0) @binding(1) var samples: texture_2d<f32>;
@group(0) @binding(2) var metaSamples: texture_2d<f32>;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = array(vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3));
  return vec4f(p[i], 0, 1);
}
@fragment fn fs(@builtin(position) frag: vec4f) -> @location(0) vec4f {
  let p = frag.xy - u.viewport * 0.5;
  let q = vec2f(p.x * u.rot.x + p.y * u.rot.y, -p.x * u.rot.y + p.y * u.rot.x) / u.scale;
  let s = (q - u.origin) / u.sampleSize;
  var color = u.dead;
  if (all(s >= vec2f(0)) && all(s < u.texSize)) {
    let v = textureLoad(samples, vec2i(floor(s)), 0).r;
    if (v > 0.0) {
      let k = select(1.0, u.densityFloor + (1.0 - u.densityFloor) * sqrt(v), u.sampleSize > 1.0);
      color = mix(u.dead, u.alive, k);
    }
  }
  if (u.metaBlend > 0.0) {
    // Megacells: one meta sample is one megacell (32768 cells) or more.
    let m = (q - u.metaOrigin) / u.metaSampleSize;
    var metaColor = u.dead;
    if (all(m >= vec2f(0)) && all(m < u.metaTexSize)) {
      let v = textureLoad(metaSamples, vec2i(floor(m)), 0).r;
      if (v > 0.0) {
        let k = select(1.0, u.densityFloor + (1.0 - u.densityFloor) * sqrt(v), u.metaSampleSize > 32768.0);
        metaColor = mix(u.dead, u.alive, k);
      }
    }
    color = mix(color, metaColor, u.metaBlend);
  }
  if (u.gridAlpha > 0.0) {
    // One pixel per line. 0.49, not 0.5: a line exactly between two pixels
    // (whole pixels per cell) must hit one of them, whatever the rounding.
    let c = fract(q + u.frac + 0.49 / u.scale) * u.scale;
    if (min(c.x, c.y) < 1.0) { color = mix(color, u.grid, u.gridAlpha); }
  }
  return color;
}`;

const GLSL_VS = `#version 300 es
void main() { vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0); gl_Position = vec4(p, 0.0, 1.0); }`;
const GLSL_FS = `#version 300 es
precision highp float;
uniform vec2 viewport; uniform float scale; uniform float sampleSize;
uniform vec2 rot; uniform vec2 origin; uniform vec2 fracOffset; uniform vec2 texSize;
uniform vec4 dead; uniform vec4 alive; uniform vec4 grid; uniform float gridAlpha; uniform float densityFloor;
uniform float metaSampleSize; uniform float metaBlend; uniform vec2 metaOrigin; uniform vec2 metaTexSize;
uniform highp sampler2D samples;
uniform highp sampler2D metaSamples;
out vec4 outColor;
void main() {
  vec2 p = vec2(gl_FragCoord.x, viewport.y - gl_FragCoord.y) - viewport * 0.5;
  vec2 q = vec2(p.x * rot.x + p.y * rot.y, -p.x * rot.y + p.y * rot.x) / scale;
  vec2 s = (q - origin) / sampleSize;
  vec4 color = dead;
  if (all(greaterThanEqual(s, vec2(0.0))) && all(lessThan(s, texSize))) {
    float v = texelFetch(samples, ivec2(floor(s)), 0).r;
    if (v > 0.0) {
      float k = sampleSize > 1.0 ? densityFloor + (1.0 - densityFloor) * sqrt(v) : 1.0;
      color = mix(dead, alive, k);
    }
  }
  if (metaBlend > 0.0) {
    vec2 m = (q - metaOrigin) / metaSampleSize;
    vec4 metaColor = dead;
    if (all(greaterThanEqual(m, vec2(0.0))) && all(lessThan(m, metaTexSize))) {
      float v = texelFetch(metaSamples, ivec2(floor(m)), 0).r;
      if (v > 0.0) {
        float k = metaSampleSize > 32768.0 ? densityFloor + (1.0 - densityFloor) * sqrt(v) : 1.0;
        metaColor = mix(dead, alive, k);
      }
    }
    color = mix(color, metaColor, metaBlend);
  }
  if (gridAlpha > 0.0) {
    vec2 c = fract(q + fracOffset + 0.49 / scale) * scale;  // as in the WGSL above
    if (min(c.x, c.y) < 1.0) color = mix(color, grid, gridAlpha);
  }
  outColor = color;
}`;

// ---- Backends ------------------------------------------------------------------

async function createWebGPU() {
  if (!self.navigator?.gpu) return null;
  const adapter = await navigator.gpu.requestAdapter({powerPreference: 'high-performance'});
  if (!adapter) return null;
  const device = await adapter.requestDevice();
  const context = canvas.getContext('webgpu');
  if (!context) return null;
  const format = navigator.gpu.getPreferredCanvasFormat();
  context.configure({device, format, alphaMode: 'opaque'});
  const shader = device.createShaderModule({code: WGSL});
  const pipeline = device.createRenderPipeline({layout: 'auto',
    vertex: {module: shader, entryPoint: 'vs'},
    fragment: {module: shader, entryPoint: 'fs', targets: [{format}]},
    primitive: {topology: 'triangle-list'}});
  const uniform = device.createBuffer({size: 128, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
  // Two r8 textures: the universe's samples and the megacells' meta samples.
  const textures = [null, null], sizes = [[0, 0], [0, 0]];
  let bindGroup = null;
  maxTexture = device.limits.maxTextureDimension2D;
  device.lost.then(info => { if (info.reason !== 'destroyed') self.postMessage({event: 'gpu-lost', message: info.message}); });
  function ensureTexture(i, w, h) {
    const size = sizes[i];
    if (textures[i] && w <= size[0] && h <= size[1]) return;
    textures[i]?.destroy();
    size[0] = Math.max(w, size[0]); size[1] = Math.max(h, size[1]);
    textures[i] = device.createTexture({size, format: 'r8unorm',
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST});
    if (textures[0] && textures[1])
      bindGroup = device.createBindGroup({layout: pipeline.getBindGroupLayout(0),
        entries: [{binding: 0, resource: {buffer: uniform}}, {binding: 1, resource: textures[0].createView()},
          {binding: 2, resource: textures[1].createView()}]});
  }
  ensureTexture(0, 1, 1);
  ensureTexture(1, 1, 1);
  return {
    name: 'webgpu',
    upload(bytes, w, h, i = 0) {
      ensureTexture(i, w, h);
      device.queue.writeTexture({texture: textures[i]}, bytes, {bytesPerRow: w, rowsPerImage: h}, [w, h]);
    },
    draw(values) {
      device.queue.writeBuffer(uniform, 0, values);
      const encoder = device.createCommandEncoder();
      const pass = encoder.beginRenderPass({colorAttachments: [{view: context.getCurrentTexture().createView(),
        loadOp: 'clear', storeOp: 'store', clearValue: {r: 0, g: 0, b: 0, a: 1}}]});
      pass.setPipeline(pipeline);
      pass.setBindGroup(0, bindGroup);
      pass.draw(3);
      pass.end();
      device.queue.submit([encoder.finish()]);
    },
    resize() {},
  };
}

function createWebGL2() {
  const gl = canvas.getContext('webgl2', {antialias: false, alpha: false, preserveDrawingBuffer: false});
  if (!gl) return null;
  const compile = (type, source) => {
    const s = gl.createShader(type);
    gl.shaderSource(s, source); gl.compileShader(s);
    if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s));
    return s;
  };
  const program = gl.createProgram();
  gl.attachShader(program, compile(gl.VERTEX_SHADER, GLSL_VS));
  gl.attachShader(program, compile(gl.FRAGMENT_SHADER, GLSL_FS));
  gl.linkProgram(program);
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(program));
  gl.useProgram(program);
  const loc = name => gl.getUniformLocation(program, name);
  const L = Object.fromEntries(['viewport', 'scale', 'sampleSize', 'rot', 'origin', 'fracOffset', 'texSize', 'dead', 'alive', 'grid', 'gridAlpha', 'densityFloor',
    'metaSampleSize', 'metaBlend', 'metaOrigin', 'metaTexSize', 'samples', 'metaSamples'].map(n => [n, loc(n)]));
  // Unit 0: the universe's samples; unit 1: the megacells' meta samples.
  const textures = [0, 1].map(unit => {
    const texture = gl.createTexture();
    gl.activeTexture(gl.TEXTURE0 + unit);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, 1, 1, 0, gl.RED, gl.UNSIGNED_BYTE, null);
    return texture;
  });
  gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
  const sizes = [[1, 1], [1, 1]];
  maxTexture = gl.getParameter(gl.MAX_TEXTURE_SIZE);
  gl.uniform1i(L.samples, 0);
  gl.uniform1i(L.metaSamples, 1);
  return {
    name: 'webgl2',
    upload(bytes, w, h, i = 0) {
      // A copy: not every WebGL implementation accepts shared views.
      const data = bytes.buffer instanceof ArrayBuffer ? bytes : bytes.slice();
      gl.activeTexture(gl.TEXTURE0 + i);
      gl.bindTexture(gl.TEXTURE_2D, textures[i]);
      const size = sizes[i];
      if (w > size[0] || h > size[1]) {
        size[0] = Math.max(w, size[0]); size[1] = Math.max(h, size[1]);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, size[0], size[1], 0, gl.RED, gl.UNSIGNED_BYTE, null);
      }
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, w, h, gl.RED, gl.UNSIGNED_BYTE, data);
    },
    draw(v) {
      gl.viewport(0, 0, canvas.width, canvas.height);
      gl.uniform2f(L.viewport, v[0], v[1]); gl.uniform1f(L.scale, v[2]); gl.uniform1f(L.sampleSize, v[3]);
      gl.uniform2f(L.rot, v[4], v[5]); gl.uniform2f(L.origin, v[6], v[7]);
      gl.uniform2f(L.fracOffset, v[8], v[9]); gl.uniform2f(L.texSize, v[10], v[11]);
      gl.uniform4f(L.dead, v[12], v[13], v[14], v[15]); gl.uniform4f(L.alive, v[16], v[17], v[18], v[19]);
      gl.uniform4f(L.grid, v[20], v[21], v[22], v[23]); gl.uniform1f(L.gridAlpha, v[24]); gl.uniform1f(L.densityFloor, v[25]);
      gl.uniform1f(L.metaSampleSize, v[26]); gl.uniform1f(L.metaBlend, v[27]);
      gl.uniform2f(L.metaOrigin, v[28], v[29]); gl.uniform2f(L.metaTexSize, v[30], v[31]);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
    },
    resize() {},
  };
}

// ---- Frames --------------------------------------------------------------------------

function uniforms() {
  const v = view, r = rect;
  const dpr = v.dpr;
  const scale = 2 ** v.zoom * dpr;
  const out = new Float32Array(32);
  out[0] = canvas.width; out[1] = canvas.height; out[2] = scale; out[3] = r ? 2 ** r.z : 1;
  out[4] = Math.cos(v.angle); out[5] = Math.sin(v.angle);
  if (r) {
    out[6] = Number((BigInt(r.sx0) << BigInt(r.z)) - v.ax) - v.dx;
    out[7] = Number((BigInt(r.sy0) << BigInt(r.z)) - v.ay) - v.dy;
    out[10] = r.width; out[11] = r.height;
  } else { out[10] = 0; out[11] = 0; }
  out[8] = v.dx - Math.floor(v.dx); out[9] = v.dy - Math.floor(v.dy);
  out.set(palette.dead, 12); out.set(palette.alive, 16); out.set(palette.grid, 20);
  // Grid lines fade in from half of GRID_FULL device pixels per cell.
  out[24] = showGrid ? Math.max(0, Math.min(1, scale / (GRID_FULL / 2) - 1)) * palette.gridAlpha : 0;
  // Sparse samples far out stay visible: density starts at 45 % of the cell colour.
  out[25] = 0.45;
  // Megacells: the meta display fades in from 512 device px per megacell
  // (2^6 cells per px), where the circuitry shows, to 64 px (2^9): the
  // activation ends with the picture of the pattern before it.
  const m = metaRect;
  if (m) {
    const cellsPerPixel = Math.log2(1 / scale);
    out[26] = 2 ** m.z;
    out[27] = Math.max(0, Math.min(1, (cellsPerPixel - 6) / 3));
    out[28] = Number((BigInt(m.sx0) << BigInt(m.z)) - v.ax) - v.dx;
    out[29] = Number((BigInt(m.sy0) << BigInt(m.z)) - v.ay) - v.dy;
    out[30] = m.width; out[31] = m.height;
  } else out[26] = 1;
  return out;
}

function frame() {
  waiting = false;
  if (!backend || !view || !palette) return;
  if (dirty) { backend.draw(uniforms()); dirty = false; }
  maybeRequest();
}

function schedule() {
  dirty = true;
  if (waiting) return;
  waiting = true;
  if (self.requestAnimationFrame) requestAnimationFrame(frame); else setTimeout(frame, 8);
}

// One extraction is outstanding at a time. A request that gets no answer
// (an engine error, a swap) is given up after two seconds.
let outstanding = false, outstandingSince = 0, lastRequest = null;
function maybeRequest() {
  if (outstanding && performance.now() - outstandingSince > 2000) { outstanding = false; lastRequest = null; }
  if (!port || !view || outstanding) return;
  const capacity = Math.min(viewCapacity, maxTexture * maxTexture);
  const want = extractionRequest(view, capacity);
  want.width = Math.min(want.width, maxTexture); want.height = Math.min(want.height, maxTexture);
  const stale = rectRevision !== revision || !rect || rect.z !== want.z || !covers(view, rect);
  if (!stale) return;
  if (lastRequest && lastRequest.revision === revision && lastRequest.z === want.z && covers(view, lastRequest)) return;
  outstanding = true;
  outstandingSince = performance.now();
  setTimeout(schedule, 2100);
  lastRequest = {...want, revision};
  port.postMessage({type: 'extract', id: ++requestId, z: want.z, sx0: want.sx0, sy0: want.sy0, width: want.width, height: want.height});
}

function onFrame(data) {
  outstanding = false;
  const bytes = data.bytes ? new Uint8Array(data.bytes) : new Uint8Array(memory.buffer, data.address, data.width * data.height);
  backend.upload(bytes, data.width, data.height);
  if (!data.bytes) port.postMessage({type: 'release', buffer: data.buffer});
  rect = {z: data.z, sx0: BigInt(data.sx0), sy0: BigInt(data.sy0), width: data.width, height: data.height};
  const meta = data.meta;
  if (meta) backend.upload(new Uint8Array(meta.bytes), meta.width, meta.height, 1);
  metaRect = meta ? {z: meta.z, sx0: BigInt(meta.sx0), sy0: BigInt(meta.sy0), width: meta.width, height: meta.height} : null;
  rectRevision = data.revision;
  schedule();
}

self.onmessage = async ({data}) => {
  switch (data.type) {
  case 'init': {
    canvas = data.canvas; viewCapacity = data.viewCapacity; memory = data.memory;
    port = data.port;
    port.onmessage = ({data}) => {
      if (data.type === 'frame') onFrame(data);
      else if (data.type === 'changed') { revision = data.revision; schedule(); }
      else if (data.type === 'extract-failed') { outstanding = false; lastRequest = null; }
    };
    try {
      backend = (!data.forceWebGL && await createWebGPU().catch(() => null)) || createWebGL2();
    } catch (error) {
      self.postMessage({event: 'renderer-failed', message: String(error.message ?? error)});
      return;
    }
    self.postMessage({event: 'renderer', backend: backend?.name ?? 'none', maxTexture});
    schedule();
    break;
  }
  case 'view':
    view = cloneView(data.view);
    if (canvas && (canvas.width !== Math.round(view.width * view.dpr) || canvas.height !== Math.round(view.height * view.dpr))) {
      canvas.width = Math.max(1, Math.round(view.width * view.dpr));
      canvas.height = Math.max(1, Math.round(view.height * view.dpr));
    }
    schedule();
    break;
  case 'palette': palette = data.palette; schedule(); break;
  case 'grid': showGrid = data.show; schedule(); break;
  }
};
