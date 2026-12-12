// i18n check (plan 0), run by `make check` in jsc:
//  - English and German have the same keys, no empty strings and the same
//    {placeholders};
//  - every key the sources use exists;
//  - no UI text is hard-coded outside web/i18n.js (a pattern scan for the
//    usual ways text reaches the page).

function assert(condition, message) { if (!condition) throw new Error(`i18n-check: ${message}`); }

function loadModule(path, names) {
  const source = readText(path).replace(/^import .*$/mg, '').replace(/^export (?=const|let|function|async|class)/mg, '');
  return new Function(`${source}\nreturn {${names.join(', ')}};`)();
}
const {STRINGS} = loadModule('web/i18n.js', ['STRINGS']);

const SOURCES = ['web/app.js', 'web/ui.js', 'web/interaction.js', 'web/files.js', 'web/coordinator-worker.js',
  'web/render-worker.js', 'web/compute-worker.js', 'web/engine-client.js', 'web/png-export.js', 'web/mp4-export.js', 'web/share-url.js',
  'web/view.js', 'web/history.js', 'web/icons.js', 'web/catalog.js', 'web/index.html'];

const problems = [];
const placeholders = text => [...text.matchAll(/\{(\w+)\}/g)].map(m => m[1]).sort().join(',');

// 1. Both languages complete and consistent.
const en = STRINGS.en, de = STRINGS.de;
for (const key of Object.keys(en)) {
  if (!(key in de)) problems.push(`missing German translation: ${key}`);
  else {
    if (!de[key].trim()) problems.push(`empty German string: ${key}`);
    if (placeholders(en[key]) !== placeholders(de[key])) problems.push(`placeholders differ: ${key}`);
  }
  if (!en[key].trim()) problems.push(`empty English string: ${key}`);
}
for (const key of Object.keys(de)) if (!(key in en)) problems.push(`German key without English source: ${key}`);

// 2. Every literal key in the sources exists. A literal counts as a key when
// its first segment is one of the namespaces in STRINGS; file names do not.
const namespaces = new Set(Object.keys(en).map(k => k.split('.')[0]));
const FILE = /\.(js|css|html|json|wasm|mc|rle|png|txt|cells|lif|life)$/;
for (const path of SOURCES) {
  const text = readText(path);
  for (const m of text.matchAll(/['"`]([a-z][a-zA-Z]*\.[a-zA-Z0-9.]+)['"`]/g)) {
    const key = m[1];
    if (FILE.test(key) || !namespaces.has(key.split('.')[0]) || key.endsWith('.')) continue;
    if (!(key in en)) problems.push(`${path}: unknown key ${key}`);
  }
}

// 3. No hard-coded UI text.
const HARD_CODED = [
  /\.(textContent|innerText|title|placeholder|ariaLabel|alt)\s*=\s*['"`][A-Za-zÄÖÜäöü]/,
  /\b(aria-label|title|placeholder|alt)="[A-Za-zÄÖÜäöü][^"$]*"/,
  /\b(toast|alert|confirm|prompt)\(\s*['"`][A-Za-zÄÖÜäöü]/,
  /setAttribute\(\s*['"](aria-label|title|placeholder|alt)['"]\s*,\s*['"`][A-Za-zÄÖÜäöü]/,
];
for (const path of SOURCES) {
  readText(path).split('\n').forEach((line, i) => {
    if (/^\s*(\/\/|\*|\/\*)/.test(line)) return;
    for (const pattern of HARD_CODED) if (pattern.test(line)) problems.push(`${path}:${i + 1}: hard-coded UI text: ${line.trim()}`);
  });
}

assert(!problems.length, '\n  ' + problems.join('\n  '));
report(`i18n-check: OK (${Object.keys(en).length} keys in English and German)`);
var testDone = true;
