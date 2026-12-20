// @strudel/codemirror ships Strudel's doc.json inlined in its dist bundle (the repo's copy is generated,
// not published). Pull it out for the reference panel, keeping what autocomplete shows.
import fs from 'fs';

const dist = fs.readFileSync(new URL('./node_modules/@strudel/codemirror/dist/index.mjs', import.meta.url), 'utf8');
const m = dist.match(/JSON\.parse\(`(\[\{"comment".*?\])`\)/s);
if (!m) throw new Error('docs not found in @strudel/codemirror dist; did the package layout change?');
const all = JSON.parse(eval('`' + m[1] + '`')); // undo the template-literal escaping

const hidden = (d) => (d.tags || []).some((t) => ['superdirtOnly', 'noAutocomplete'].includes(t.originalTitle ?? t));
const seen = new Set();
const docs = all
  .filter((d) => d.name && !d.name.startsWith('_') && d.kind !== 'package' && !hidden(d))
  .filter((d) => !seen.has(d.name) && seen.add(d.name))
  .map((d) => ({
    name: d.name,
    synonyms: d.synonyms || [],
    description: d.description || '',
    params: (d.params || []).map((p) => ({ name: p.name, type: p.type?.names?.join(' | ') || '', description: p.description || '' })),
    examples: d.examples || [],
  }))
  .sort((a, b) => a.name.localeCompare(b.name));

// the plugin's own functions (plugin-docs.json, same shape), listed among Strudel's
const ours = JSON.parse(fs.readFileSync(new URL('./plugin-docs.json', import.meta.url), 'utf8'));
const clash = ours.filter((d) => seen.has(d.name)).map((d) => d.name);
if (clash.length) throw new Error(`plugin-docs.json names functions Strudel already documents: ${clash.join(', ')}`);
const all2 = [...docs, ...ours].sort((a, b) => a.name.localeCompare(b.name));

fs.writeFileSync(new URL('./ui/docs.json', import.meta.url), JSON.stringify(all2));
console.log(`extracted ${docs.length} docs + ${ours.length} of ours`);
