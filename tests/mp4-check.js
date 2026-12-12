// MP4 muxer check (web/mp4-export.js), run by `make check` in jsc: muxes fake
// H.264 samples and walks the box tree back: sizes nest exactly, the sample
// table matches the samples, and the chunk offset points at the first sample.

function assert(condition, message) { if (!condition) throw new Error(`mp4-check: ${message}`); }
function loadModule(path, names) {
  const source = readText(path).replace(/^import .*$/mg, '').replace(/^export (?=const|let|function|async|class)/mg, '');
  return new Function(`${source}\nreturn {${names.join(', ')}};`)();
}
const {muxMp4} = loadModule('web/mp4-export.js', ['muxMp4']);

const samples = [];
for (let i = 0; i < 7; ++i) samples.push({data: Uint8Array.from({length: 10 + i * 3}, (_, j) => (i * 31 + j) & 255), key: i % 3 === 0});
const description = Uint8Array.of(1, 0x64, 0, 0x28, 0xff, 0xe1, 0, 0);
const file = muxMp4({width: 640, height: 360, fps: 30, description, samples});
const view = new DataView(file.buffer);
const type = at => String.fromCharCode(...file.subarray(at + 4, at + 8));
const CONTAINERS = new Set(['moov', 'trak', 'mdia', 'minf', 'stbl', 'dinf']);
const found = {};
function walk(start, end, depth) {
  let at = start;
  while (at < end) {
    const size = view.getUint32(at), name = type(at);
    assert(size >= 8 && at + size <= end, `box ${name} at ${at} overflows its parent`);
    found[name] = at;
    if (CONTAINERS.has(name)) walk(at + 8, at + size, depth + 1);
    at += size;
  }
  assert(at === end, `boxes do not fill their parent exactly (depth ${depth})`);
}
walk(0, file.length, 0);
for (const name of ['ftyp', 'moov', 'mvhd', 'tkhd', 'mdhd', 'hdlr', 'stsd', 'stts', 'stss', 'stsc', 'stsz', 'stco', 'mdat'])
  assert(name in found, `missing ${name}`);
const stsz = found.stsz;
assert(view.getUint32(stsz + 16) === samples.length, 'stsz sample count');
samples.forEach((s, i) => assert(view.getUint32(stsz + 20 + 4 * i) === s.data.length, `stsz size ${i}`));
const stss = found.stss;
assert(view.getUint32(stss + 12) === 3 && view.getUint32(stss + 16) === 1 && view.getUint32(stss + 20) === 4, 'stss key frames');
const offset = view.getUint32(found.stco + 16);
assert(offset === found.mdat + 8, 'chunk offset points at the first sample');
assert(file.subarray(offset, offset + samples[0].data.length).every((b, j) => b === samples[0].data[j]), 'first sample bytes');
const avcC = file.indexOf(0x61, found.stsd);  // 'a' of avc1/avcC; just check the description is present
assert(avcC > 0 && String.fromCharCode(...file.subarray(found.stsd + 16 + 4, found.stsd + 16 + 8)) === 'avc1', 'avc1 sample entry');

report(`mp4-check: OK (${file.length} bytes, ${samples.length} samples)`);
var testDone = true;
