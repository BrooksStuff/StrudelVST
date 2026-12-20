// Plugin editor: Strudel's own CodeMirror setup (themes, keybindings, autocomplete + hover docs,
// mini-notation highlighting, sliders, inline widgets) in a WebView. Sound comes from the plugin; this
// page evaluates the same code again to highlight, draw visuals and show sliders at the DAW's playhead.
import * as cm from '@strudel/codemirror';
import * as core from '@strudel/core';
import * as mini from '@strudel/mini';
import * as tonal from '@strudel/tonal';
import * as xen from '@strudel/xen';
import * as draw from '@strudel/draw';
import { transpiler } from '@strudel/transpiler';
import '../node_modules/@strudel/webaudio/scope.mjs'; // .scope/.tscope/.fscope, fed by superdough-shim
import '../node_modules/@strudel/webaudio/spectrum.mjs';
import { scope as pluginScope, noteState } from '../shared.js';
import { scopeData, wanted } from './superdough-shim.js';
import docs from './docs.json';
import { callAt } from './call-at.mjs';
import { keymap, showTooltip } from '@codemirror/view';
import { Prec, StateEffect, StateField } from '@codemirror/state';

const { initEditor, codemirrorSettings, defaultSettings, compartments, extensions, parseBooleans, activateTheme, themes } = cm;

// --- JUCE bridge: same protocol as JUCE's webview-interop getNativeFunction ---
const pending = new Map();
let nextId = 0;
window.__JUCE__.backend.addEventListener('__juce__complete', ({ promiseId, result }) => {
  pending.get(promiseId)?.(result);
  pending.delete(promiseId);
});
const native = (name) => (...params) =>
  new Promise((resolve) => {
    const resultId = nextId++;
    pending.set(resultId, resolve);
    window.__JUCE__.backend.emitEvent('__juce__invoke', { name, params, resultId });
  });
const plugin = Object.fromEntries(
  ['evaluate', 'getState', 'setMode', 'setSlider', 'dispatch', 'getScope', 'chooseSampleFolder', 'setSampleFolder', 'rescanSamples', 'listSounds', 'preview', 'stopPreview',
   'listPresets', 'evaluateBlock', 'stopBlocks', 'getBlocks', 'loadPreset', 'savePreset', 'presetExists', 'deletePreset', 'exportPreset', 'importPreset', 'showPresetFolder'].map(
    (n) => [n, native(n)],
  ),
);

const $ = (id) => document.getElementById(id);
const esc = (s) => String(s).replace(/[&<>]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;' })[c]);
const status = (text, error = false) => {
  $('status').textContent = text;
  $('status').className = error ? 'error' : '';
  if (error) logLine(text, true);
};
function logLine(text, error = false) {
  const el = document.createElement('div');
  el.className = error ? 'error' : '';
  el.textContent = `${new Date().toLocaleTimeString()}  ${text}`;
  $('console').prepend(el);
  while ($('console').children.length > 300) $('console').lastChild.remove();
}

// --- editor ---
const pluginDefaults = { ...defaultSettings, isAutoCompletionEnabled: true, isTooltipEnabled: true, isBracketMatchingEnabled: true };
const settings = localStorage.getItem('codemirror-settings') ? { ...pluginDefaults, ...codemirrorSettings.get() } : pluginDefaults;
codemirrorSettings.set(settings);
let view;
let pattern = null;
let cycle = 0;

// shared.js stubs first, then codemirror (its sliderWithID drives the slider widgets)
await core.evalScope(core, mini, tonal, xen, draw, pluginScope, cm);
const highlighter = core.repl({
  transpiler,
  getTime: () => cycle,
  setInterval: () => 0,
  clearInterval: () => {},
  onSchedule: () => {},
  afterEval: ({ meta }) => {
    cm.updateMiniLocations(view, meta?.miniLocations || []);
    const widgets = meta?.widgets || [];
    cm.updateSliderWidgets(view, widgets.filter((w) => w.type === 'slider'));
    cm.updateWidgets(view, widgets.filter((w) => w.type !== 'slider'));
  },
});
core.setTime(() => cycle); // .draw()/.scope() animate at the DAW playhead

// visuals (pianoroll, punchcard, spiral, ...) and highlighting, like StrudelMirror
const drawTime = [-2, 2];
const scheduler = { now: () => cycle, pattern: core.silence };
const drawer = new draw.Drawer((haps, time, _, painters) => {
  cm.highlightMiniLocations(view, time, haps.filter((h) => h.isActive(time)));
  const ctx = draw.getDrawContext();
  if (painters.length) painters.forEach((p) => p(ctx, time, haps, drawTime));
}, drawTime);

// --- blocks: the engine keeps which blocks play; here their positions follow edits ---
let blocks = []; // { id, from, to, evalFrom, stop? }, as in js/entry.js
let shownBlocks = []; // the blocks (and positions) of the last local evaluation, for slider ids
const playing = () => blocks.filter((b) => b.stop === undefined || cycle < b.stop);
async function refreshBlocks() {
  blocks = JSON.parse((await plugin.getBlocks()) || '[]');
}
function blockAtCursor() {
  const doc = view.state.doc;
  const line = doc.lineAt(view.state.selection.main.head);
  if (!line.text.trim()) return null;
  let a = line.number, z = line.number;
  while (a > 1 && doc.line(a - 1).text.trim()) a--;
  while (z < doc.lines && doc.line(z + 1).text.trim()) z++;
  return { from: doc.line(a).from, to: doc.line(z).to };
}
// the playing blocks' code at their places, everything else blanked
function playingCode() {
  const doc = view.state.doc.toString();
  const blank = (t) => t.replace(/[^\n]/g, ' ');
  let out = '', pos = 0;
  for (const b of playing().sort((x, y) => x.from - y.from)) {
    if (b.from < pos) continue;
    out += blank(doc.slice(pos, b.from)) + doc.slice(b.from, b.to);
    pos = b.to;
  }
  return out + blank(doc.slice(pos));
}

async function localEvaluate() {
  draw.cleanupDraw(true);
  shownBlocks = playing().map((b) => ({ ...b }));
  const code = playingCode();
  if (!code.trim()) {
    cm.updateMiniLocations(view, []);
    cm.updateSliderWidgets(view, []);
    cm.updateWidgets(view, []);
    pattern = scheduler.pattern = core.silence;
    return drawer.invalidate(scheduler);
  }
  const p = await highlighter.evaluate(code, false);
  if (p) {
    pattern = p;
    scheduler.pattern = p;
    drawer.invalidate(scheduler);
  }
}

async function update() {
  const code = view.state.doc.toString();
  const err = await plugin.evaluate(code);
  if (err) return status(err, true);
  cm.flash(view);
  status('updated');
  await refreshBlocks();
  await localEvaluate();
  return true;
}

// Shift+Enter: evaluate only the block under the cursor; the others keep playing as they are
async function updateBlock() {
  const b = blockAtCursor();
  if (!b) return status('Shift+Enter: put the cursor in a block (lines between blank lines)');
  const err = await plugin.evaluateBlock(view.state.doc.toString(), b.from, b.to, JSON.stringify(blocks));
  if (err) return status(err, true);
  cm.flash(view);
  status(`block updated (lines ${view.state.doc.lineAt(b.from).number}-${view.state.doc.lineAt(b.to).number})`);
  await refreshBlocks();
  await localEvaluate();
}

// Ctrl+.: the block under the cursor stops at the end of the current cycle
async function stopBlock() {
  const b = blockAtCursor();
  if (!b) return status('Ctrl+.: put the cursor in a playing block');
  const at = await plugin.stopBlocks(b.from, b.to, JSON.stringify(blocks));
  if (at < 0) return status('that block is not playing');
  await refreshBlocks();
  status(`block stops at the end of cycle ${at}`);
}

const initial = await plugin.getState();
const onChange = (v) => {
  if (v.docChanged)
    blocks = blocks.map((b) => ({ ...b, from: v.changes.mapPos(b.from, -1), to: v.changes.mapPos(b.to, 1) }));
};
// parameter hints: inside foo( ... ), a tooltip with foo's parameter names, the current one bold
const docByName = new Map();
for (const d of docs) for (const n of [d.name, ...d.synonyms]) if (d.params.length && !docByName.has(n)) docByName.set(n, d);
const paramHint = StateField.define({
  create: () => null,
  update(_, tr) {
    const pos = tr.state.selection.main.head;
    const call = parseBooleans(settings.isTooltipEnabled) && callAt(tr.state.doc.sliceString(0, pos));
    const d = call?.name && docByName.get(call.name);
    if (!d) return null;
    return {
      pos,
      above: true, // autocomplete opens below
      create: () => {
        const dom = document.createElement('div');
        dom.className = 'param-hint';
        const p = d.params[Math.min(call.arg, d.params.length - 1)];
        dom.innerHTML =
          `<code>${esc(call.name)}(${d.params.map((x) => (x === p ? `<b>${esc(x.name)}</b>` : esc(x.name))).join(', ')})</code>` +
          `<div><i>${esc(p.type)}</i> ${p.description.replace(/^<p>|<\/p>$/g, '')}</div>`;
        return { dom };
      },
    };
  },
  provide: (f) => showTooltip.from(f),
});

view = initEditor({ root: $('editor'), initialCode: initial.code, onChange, onEvaluate: update, onStop: stopBlock });
view.dispatch({
  effects: StateEffect.appendConfig.of(Prec.highest(keymap.of([{ key: 'Shift-Enter', run: () => (updateBlock(), true) }]))),
});
applyFont();
view.focus();
await refreshBlocks();
await localEvaluate();
drawer.start(scheduler);

$('update').onclick = update;
$('mode').value = String(initial.mode);
$('mode').onchange = (e) => plugin.setMode(Number(e.target.value));

// sliders: codemirror posts cm-slider messages; mirror the value into the plugin's engine
// (slider ids are their position when evaluated; a block evaluated before later edits has its own)
window.addEventListener('message', (e) => {
  if (e.data?.type !== 'cm-slider') return;
  const at = Number(String(e.data.id).replace('slider_', ''));
  const b = shownBlocks.find((x) => at >= x.from && at <= x.to);
  plugin.setSlider(b ? `slider_${at - b.from + b.evalFrom}` : e.data.id, e.data.value);
});

// mousex/mousey/keyDown: forward to the engine
let lastMouse = 0;
document.addEventListener('mousemove', (e) => {
  const now = performance.now();
  if (now - lastMouse < 30) return;
  lastMouse = now;
  plugin.dispatch('mousemove', JSON.stringify({ clientX: e.clientX / document.body.clientWidth, clientY: e.clientY / document.body.clientHeight }));
});
for (const type of ['keydown', 'keyup']) window.addEventListener(type, (e) => !e.repeat && plugin.dispatch(type, JSON.stringify({ key: e.key })));

// --- playhead / state polling ---
let lastCycle = 0;
let lastNotes = '';
async function frame() {
  const s = await plugin.getState();
  cycle = s.cycle;
  if (cycle < lastCycle - 0.01) drawer.invalidate(scheduler); // transport jumped back
  if (blocks.some((b) => b.stop !== undefined && cycle >= b.stop && shownBlocks.some((x) => x.id === b.id)))
    localEvaluate(); // a stopped block ended: stop highlighting it
  lastCycle = cycle;
  // MIDI notes into the plugin, so .cue() here highlights and draws what plays
  if (s.notes && String(s.notes) !== lastNotes) {
    lastNotes = String(s.notes);
    s.notes.forEach((v, i) => (noteState[i] = { held: (v & 1) === 1, presses: v >> 1 }));
    drawer.invalidate(scheduler);
  }
  $('dot').className = s.playing ? 'on' : '';
  if (document.activeElement !== $('mode')) $('mode').value = String(s.mode);
  $('receiver').hidden = s.mode < 2;
  if (s.mode >= 2)
    $('receiver').innerHTML = `This instance outputs <b>MIDI port ${s.mode}</b>: notes from <code>.midi(${s.mode})</code> patterns
      in any other Strudel instance.<br>Its own code doesn't play. Put the instrument you want on a track whose
      <b>MIDI From</b> is this track, choosing <b>Strudel</b> in the second menu.<br>Pick "audio out" or "midi out" above to code here again.`;
  s.logs?.forEach((l) => logLine(l, /error|not found|cannot|could not/i.test(l)));
  $('folder').value = s.sampleFolder || '';
  $('soundCount').textContent = s.sampleFolder ? `${s.soundCount} sounds loaded` : 'no folder chosen';
  for (const id of wanted) {
    const data = await plugin.getScope(id);
    if (data) scopeData[id] = Float32Array.from(data);
  }
  wanted.clear();
  setTimeout(frame, 16);
}
frame();

// --- side panel: reference / sounds / console / settings ---
for (const b of document.querySelectorAll('[data-tab]'))
  b.onclick = () => {
    const open = !$('panel').classList.contains('open') || $('panel').dataset.tab !== b.dataset.tab;
    $('panel').classList.toggle('open', open);
    $('panel').dataset.tab = b.dataset.tab;
    document.querySelectorAll('.tab').forEach((t) => (t.hidden = t.id !== `tab-${b.dataset.tab}`));
    if (b.dataset.tab === 'sounds') renderSounds();
    if (b.dataset.tab === 'presets') renderPresets();
  };

const insert = (text) => {
  view.dispatch(view.state.replaceSelection(text));
  view.focus();
};

// reference
$('docs').innerHTML = docs
  .map(
    (d, i) => `<details class="doc" data-i="${i}">
  <summary>${d.name}${d.synonyms.length ? `<span class="syn">${d.synonyms.join(', ')}</span>` : ''}</summary>
  ${d.description}
  ${d.params.length ? `<ul>${d.params.map((p) => `<li><code>${p.name}</code> <i>${esc(p.type)}</i> ${p.description.replace(/^<p>|<\/p>$/g, '')}</li>`).join('')}</ul>` : ''}
  ${d.examples.map((x, j) => `<pre>${esc(x)}<button data-ex="${i}:${j}">insert</button></pre>`).join('')}
</details>`,
  )
  .join('');
$('docs').onclick = (e) => {
  const ex = e.target.dataset?.ex;
  if (!ex) return;
  const [i, j] = ex.split(':').map(Number);
  insert(docs[i].examples[j]);
};
$('search').oninput = (e) => {
  const q = e.target.value.toLowerCase();
  for (const el of $('docs').children) {
    const d = docs[el.dataset.i];
    el.hidden = q && !d.name.toLowerCase().includes(q) && !d.synonyms.some((s) => s.toLowerCase().includes(q));
  }
};

// sounds: built-in synths + the sample folder
const SYNTHS = ['sine', 'triangle', 'square', 'sawtooth', 'supersaw', 'pulse', 'sbd', 'white', 'pink', 'brown', 'crackle', 'bytebeat', 'zzfx', 'z_sine', 'z_sawtooth', 'z_triangle', 'z_square', 'z_tan', 'z_noise', 'bus'];
async function renderSounds() {
  const samples = (await plugin.listSounds()) || [];
  const q = $('soundSearch').value.toLowerCase();
  const item = (name, n) => (name.includes(q) ? `<button class="sound" data-s="${esc(name)}" data-count="${n}">${esc(name)}${n > 1 ? `<sup>${n}</sup>` : ''}</button>` : '');
  $('soundList').innerHTML =
    `<h3>synths</h3>${SYNTHS.map((s) => item(s, 0)).join('')}` +
    `<h3>samples${samples.length ? '' : ' (choose a folder in settings)'}</h3>${samples.map(([s, n]) => item(s, n)).join('')}`;
}
$('soundSearch').oninput = renderSounds;
// click: hear it (‹ › step through its samples); double-click or insert: put s("name:n") in the code
let picked = null; // { s, n, count }
const pickedName = () => (picked.n ? `${picked.s}:${picked.n}` : picked.s);
function playPicked() {
  plugin.preview(picked.s, picked.n);
  $('picked').textContent = pickedName() + (picked.count > 1 ? `  (${picked.n + 1}/${picked.count})` : '');
  $('soundBar').hidden = false;
  $('prevSample').hidden = $('nextSample').hidden = picked.count <= 1;
}
$('soundList').onclick = (e) => {
  const b = e.target.closest('.sound');
  if (!b) return;
  picked = { s: b.dataset.s, n: 0, count: Number(b.dataset.count) };
  playPicked();
};
$('soundList').ondblclick = (e) => e.target.closest('.sound') && $('insertSound').click();
const step = (d) => ((picked.n = (picked.n + d + picked.count) % picked.count), playPicked());
$('prevSample').onclick = () => step(-1);
$('nextSample').onclick = () => step(1);
$('stopSound').onclick = () => plugin.stopPreview();
$('insertSound').onclick = () => insert(`s("${pickedName()}")`);

// settings: sample folder (kept by the plugin) and editor settings (kept in the WebView's storage)
// presets: the editor's code as .txt files (see StrudelEditor in Plugin.cpp)
let currentPreset = '';
async function renderPresets() {
  const names = (await plugin.listPresets()) || [];
  const q = $('presetSearch').value.toLowerCase();
  $('presetList').replaceChildren(
    ...names
      .filter((n) => n.toLowerCase().includes(q))
      .map((name) => {
        const row = document.createElement('div');
        row.className = 'preset' + (name === currentPreset ? ' current' : '');
        const btn = (cls, text, title, fn) => {
          const b = document.createElement('button');
          b.className = cls;
          b.textContent = text;
          b.title = title;
          b.onclick = fn;
          row.append(b);
        };
        btn('load', name, 'load and play', () => loadPreset(name));
        btn('act', 'export', 'save a copy as a text file', async () => {
          const path = await plugin.exportPreset(name, await plugin.loadPreset(name));
          if (path) status(`exported ${path}`);
        });
        btn('act', 'delete', 'delete this preset', async () => {
          if (!confirm(`Delete preset "${name}"?`)) return;
          await plugin.deletePreset(name);
          if (currentPreset === name) currentPreset = '';
          renderPresets();
        });
        return row;
      }),
  );
  if (!names.length) $('presetList').textContent = 'No presets yet: name your code above and save it.';
}
async function loadPreset(name) {
  const code = await plugin.loadPreset(name);
  view.dispatch({ changes: { from: 0, to: view.state.doc.length, insert: code } });
  currentPreset = $('presetName').value = name;
  if (await update()) status(`loaded preset "${name}"`);
  renderPresets();
}
$('savePreset').onclick = async () => {
  const name = $('presetName').value.trim();
  if (!name) return $('presetName').focus();
  if (name !== currentPreset && (await plugin.presetExists(name)) && !confirm(`Replace preset "${name}"?`)) return;
  const saved = await plugin.savePreset(name, view.state.doc.toString());
  if (!saved) return status(`couldn't save preset "${name}"`, true);
  currentPreset = $('presetName').value = saved;
  status(`saved preset "${saved}"`);
  renderPresets();
};
$('presetName').onkeydown = (e) => { if (e.key === 'Enter') $('savePreset').click(); }; // returning false would cancel every other key
$('presetSearch').oninput = renderPresets;
$('importPreset').onclick = async () => {
  const name = await plugin.importPreset();
  if (name) await loadPreset(name);
};
$('showPresets').onclick = () => plugin.showPresetFolder();

$('chooseFolder').onclick = () => plugin.chooseSampleFolder();
$('folder').onchange = (e) => plugin.setSampleFolder(e.target.value.trim());
$('rescan').onclick = () => plugin.rescanSamples();

const TOGGLES = {
  isAutoCompletionEnabled: 'autocomplete',
  isTooltipEnabled: 'hover documentation',
  isPatternHighlightingEnabled: 'highlight active events',
  isFlashEnabled: 'flash on update',
  isLineNumbersDisplayed: 'line numbers',
  isActiveLineHighlighted: 'highlight active line',
  isBracketMatchingEnabled: 'bracket matching',
  isBracketClosingEnabled: 'auto-close brackets',
  isLineWrappingEnabled: 'line wrapping',
  isTabIndentationEnabled: 'tab indents',
  isMultiCursorEnabled: 'multi-cursor (ctrl+click)',
};
$('theme').innerHTML = Object.keys(themes).map((t) => `<option>${t}</option>`).join('');
$('theme').value = settings.theme;
$('keybindings').value = settings.keybindings;
$('fontSize').value = settings.fontSize;
$('fontFamily').value = settings.fontFamily;
$('toggles').innerHTML = Object.entries(TOGGLES)
  .map(([k, label]) => `<label><input type="checkbox" data-k="${k}" ${parseBooleans(settings[k]) ? 'checked' : ''}> ${label}</label>`)
  .join('');

function setSetting(key, value) {
  settings[key] = value;
  codemirrorSettings.set({ ...settings }); // a persistentAtom: whole object, kept in localStorage
  if (extensions[key]) view.dispatch({ effects: compartments[key].reconfigure(extensions[key](parseBooleans(value))) });
  if (key === 'theme') activateTheme(value);
  applyFont();
}
function applyFont() {
  $('editor').style.fontSize = settings.fontSize + 'px';
  view.scrollDOM.style.fontFamily = settings.fontFamily;
}
$('theme').onchange = (e) => setSetting('theme', e.target.value);
$('keybindings').onchange = (e) => setSetting('keybindings', e.target.value);
$('fontSize').onchange = (e) => setSetting('fontSize', Number(e.target.value));
$('fontFamily').onchange = (e) => setSetting('fontFamily', e.target.value);
$('toggles').onchange = (e) => setSetting(e.target.dataset.k, e.target.checked);
$('resetSettings').onclick = () => {
  codemirrorSettings.set(pluginDefaults);
  location.reload();
};
