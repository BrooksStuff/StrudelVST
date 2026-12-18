// Bundled by esbuild into an IIFE that runs inside QuickJS in the plugin. The C++ side calls:
//   __strudelEval(code) -> '' or error message (whole document; blocks are split at blank lines)
//   __strudelEvalBlock(doc, from, to, blocksJson) -> '' or error: only the block [from, to) of doc
//   __strudelStopBlocks(from, to, blocksJson, atCycle): blocks overlapping [from, to) go silent at atCycle
//   __strudelBlocks() -> JSON [{ id, from, to, evalFrom, stop? }] (positions in the last evaluated doc)
//   __strudelQuery(begin, end, cps, sampleRate, midiMode) -> JSON [{ b, d, v | m | o, p? }]
//     v: superdough value (audio), m: MIDI messages, o: OSC key/values, p: index for __strudelPcm
//   __strudelPcm(i) -> Float32Array rendered for event p = i (bytebeat, zzfx)
//   __strudelSettings() -> JSON { maxPolyphony, samplePaths }
//   __strudelSetSlider(id, value), __strudelSetCC(chan, cc, value), __strudelSetNote(note, held, presses),
//   __strudelDispatch(type, event)
import './engine-env.js';
import * as core from '@strudel/core';
import * as mini from '@strudel/mini';
import * as tonal from '@strudel/tonal';
import * as xen from '@strudel/xen';
import * as draw from '@strudel/draw';
import { transpiler, registerWidgetType, registerTranspilerPlugin } from '@strudel/transpiler';
import { scope, settings, resetSettings, sliderValues, ccValues, noteState } from './shared.js';
import { buildSamples } from './zzfx.js';

const { Pattern, repl, evalScope, noteToMidi, midiToFreq, silence, stack, isPattern } = core;

// ---- blocks (Tidal-style): Shift+Enter evaluates the lines between blank lines, Ctrl+. stops them ----
// Every labelled pattern is kept under the block it was written in; the playing pattern stacks them all.
let live = new Map(); // `${block}/${label}` -> { block, label, pat }
let blocks = []; // { id, from, to, evalFrom, stop? }
let nextBlock = 1;
let allFns = [], eachFn; // all() / each(): global, from the last evaluation that called them
let evalRanges = [], evalBlock, labelled, anon, lastStatementPos, evalAll, evalEach;

// "label: pat" becomes pat.p('label', <source offset>) so p() knows which block it is in
registerTranspilerPlugin({
  walk: () => ({
    enter(node) {
      if (node.type === 'Program') lastStatementPos = node.body.at(-1)?.start ?? 0;
      if (node.type !== 'LabeledStatement' || node.body.type !== 'ExpressionStatement') return false;
      // single quotes: double-quoted strings would be parsed as mini-notation
      const lit = (value) => ({ type: 'Literal', value, raw: typeof value === 'string' ? `'${value}'` : String(value) });
      this.replace({
        type: 'ExpressionStatement',
        expression: {
          type: 'CallExpression',
          callee: { type: 'MemberExpression', object: node.body.expression, property: { type: 'Identifier', name: 'p' } },
          arguments: [lit(node.label.name), lit(node.start)],
        },
      });
      return true;
    },
  }),
});

const blockAt = (pos) => evalBlock ?? evalRanges.find((b) => pos >= b.from && pos <= b.to)?.id ?? 'doc';

// replaces the repl's own label handling (installed again on every evaluation)
function installBlockMethods() {
  Pattern.prototype.p = function (label, pos = -1) {
    label = String(label);
    labelled = true;
    if (label.startsWith('_') || label.endsWith('_')) return silence; // muted
    const block = blockAt(pos);
    const id = label.includes('$') ? `${label}${anon++}` : label;
    live.set(`${block}/${id}`, { block, label: id, pat: this });
    return this;
  };
  globalThis.all = (f) => (evalAll.push(f), silence);
  globalThis.each = (f) => ((evalEach = f), silence);
  globalThis.hush = () => (live.clear(), silence);
}

function splitBlocks(code) {
  const out = [];
  let pos = 0, start = -1, end = 0;
  for (const line of code.split('\n')) {
    if (line.trim()) {
      if (start < 0) start = pos;
      end = pos + line.length;
    } else if (start >= 0) {
      out.push({ from: start, to: end });
      start = -1;
    }
    pos += line.length + 1;
  }
  if (start >= 0) out.push({ from: start, to: end });
  return out;
}

function compose() {
  let entries = [...live.values()];
  const solo = entries.filter((e) => e.label.length > 1 && e.label.startsWith('S'));
  if (solo.length) entries = solo;
  const stops = new Map(blocks.filter((b) => b.stop !== undefined).map((b) => [b.id, b.stop]));
  let pat = stack(
    ...entries.map(({ block, label, pat }) => {
      if (label) {
        pat = pat.withState((st) => st.setControls({ id: label }));
        if (eachFn) pat = eachFn(pat);
      }
      const stop = stops.get(block);
      return stop === undefined ? pat : pat.filterHaps((h) => !h.whole || h.whole.begin.valueOf() < stop);
    }),
  );
  for (const f of allFns) pat = f(pat);
  pattern = pat;
}

// Strudel never starts its own clock here: the plugin drives time from the DAW playhead.
const r = repl({
  transpiler,
  getTime: () => 0,
  setInterval: () => 0,
  clearInterval: () => {},
  onSchedule: () => {},
  beforeEval: installBlockMethods,
});

// code: what to evaluate; block: the block id it all belongs to (block eval) or undefined (whole doc)
async function run(code, block) {
  await ready;
  const saved = { live: new Map(live), allFns, eachFn };
  labelled = false;
  anon = 0;
  evalAll = [];
  evalEach = undefined;
  evalBlock = block;
  const result = await r.evaluate(code, false);
  if (r.state.evalError) {
    ({ live, allFns, eachFn } = saved); // the previous patterns keep playing
    return String(r.state.evalError.message || r.state.evalError);
  }
  if (!labelled) {
    const b = block ?? blockAt(lastStatementPos);
    live.set(`${b}/`, { block: b, label: '', pat: isPattern(result) ? result : silence });
  }
  if (block === undefined || evalAll.length) allFns = evalAll;
  if (block === undefined || evalEach) eachFn = evalEach;
  return '';
}

// Visuals are drawn by the editor; here they only need to exist (and scopes must feed an analyser).
Pattern.prototype.draw = function () {
  return this;
};
for (const name of ['animate', 'pianoroll', 'punchcard', 'wordfall', 'spiral', 'pitchwheel', 'print'])
  Pattern.prototype[name] = Pattern.prototype.draw;
core.registerControl('markcss'); // the editor gets this from @strudel/codemirror
for (const name of ['scope', 'tscope', 'fscope', 'spectrum'])
  Pattern.prototype[name] = function (config = {}) {
    return this.analyze(config.id ?? 1);
  };
// inline widgets: same registration as the editor so the transpiler hands out the same ids
for (const name of ['_pianoroll', '_punchcard', '_spiral', '_scope', '_pitchwheel', '_spectrum', '_print']) {
  registerWidgetType(name);
  Pattern.prototype[name] = function (id) {
    return name === '_scope' || name === '_spectrum' ? this.analyze(id) : this;
  };
}

const ready = evalScope(core, mini, tonal, xen, draw, scope);
let pattern = null;

globalThis.__strudelEval = async (code) => {
  await ready;
  resetSettings();
  const ranges = splitBlocks(code).map((b) => ({ ...b, id: `b${nextBlock++}`, evalFrom: b.from }));
  const before = live;
  live = new Map();
  evalRanges = ranges;
  const err = await run(code, undefined);
  if (err) {
    live = before;
    return err;
  }
  blocks = ranges;
  compose();
  return '';
};

const overlapping = (list, from, to) => list.filter((b) => b.from <= to && b.to >= from).map((b) => b.id);

globalThis.__strudelEvalBlock = async (doc, from, to, blocksJson) => {
  const current = JSON.parse(blocksJson || '[]');
  const replaced = overlapping(current, from, to);
  // the block alone, at its place in the document (so positions, sliders and highlights line up)
  const code = doc.slice(0, from).replace(/[^\n]/g, ' ') + doc.slice(from, to) + doc.slice(to).replace(/[^\n]/g, ' ');
  const before = live;
  live = new Map([...live].filter(([, e]) => !replaced.includes(e.block)));
  const id = `b${nextBlock++}`;
  const err = await run(code, id);
  if (err) {
    live = before;
    return err;
  }
  blocks = [...current.filter((b) => !replaced.includes(b.id)), { id, from, to, evalFrom: from }].sort((a, b) => a.from - b.from);
  compose();
  return '';
};

globalThis.__strudelStopBlocks = (from, to, blocksJson, atCycle) => {
  blocks = JSON.parse(blocksJson || '[]');
  const ids = overlapping(blocks, from, to);
  for (const b of blocks) if (ids.includes(b.id)) b.stop = atCycle;
  compose();
  return ids.length;
};

globalThis.__strudelBlocks = () => JSON.stringify(blocks);

globalThis.__strudelSettings = () =>
  JSON.stringify({ maxPolyphony: settings.maxPolyphony, samplePaths: settings.samplePaths });
globalThis.__strudelSetSlider = (id, value) => (sliderValues[id] = value);
globalThis.__strudelSetNote = (note, held, presses) => (noteState[note] = { held, presses });
globalThis.__strudelSetCC = (chan, cc, value) => {
  ccValues[`${chan}:${cc}`] = value;
  ccValues[`any:${cc}`] = value;
};

// ---- values -> plain JSON for the C++ superdough port ----
const toMidi = (n) => (typeof n === 'string' ? noteToMidi(n) : n);
const plain = (x) => {
  if (x instanceof Set) return [...x];
  if (Array.isArray(x)) return x.map(plain);
  if (x && typeof x === 'object') {
    if (typeof x.valueOf === 'function' && typeof x.valueOf() === 'number') return x.valueOf(); // Fraction
    const o = {};
    for (const k in x) if (typeof x[k] !== 'function') o[k] = plain(x[k]);
    return o;
  }
  return x;
};
// lfo/env/bmod come as { __ids: Set, [id]: params }; superdough iterates __ids in order
const modList = (m) => [...m.__ids].map((id) => ({ ...plain(m[id]), id }));
const CURVED = { gain: 0.8, postgain: 1, delay: 0, busgain: 1, shapevol: 1, distortvol: 1 };

function audioValue(value) {
  const v = plain(value);
  for (const k in settings.defaults) v[k] ??= settings.defaults[k];
  if (settings.gainCurve) for (const k in CURVED) v[k] = settings.gainCurve(v[k] ?? CURVED[k]);
  if (typeof v.note === 'string') v.note = noteToMidi(v.note);
  if (v.s !== undefined) {
    let bank = v.bank && String(v.bank).toLowerCase();
    if (bank) bank = settings.bankAliases[bank] ?? bank;
    let s = String(v.s).toLowerCase();
    if (bank) s = `${bank}_${s}`;
    v.s = settings.soundAliases[s] ?? s;
    delete v.bank;
  }
  for (const type of ['lfo', 'env', 'bmod']) {
    if (value[type]?.__ids) v[type] = modList(value[type]);
    if (Array.isArray(value.FX)) value.FX.forEach((fx, i) => fx?.[type]?.__ids && (v.FX[i][type] = modList(fx[type])));
  }
  return v;
}

// ---- MIDI out (port of @strudel/midi's message building) ----
const GM = { bd: 36, rim: 37, sd: 38, cp: 39, lt: 41, hh: 42, mt: 45, oh: 46, ht: 48, cr: 49, rd: 51, cb: 56 };
const normalize = (value = 0, min = 0, max = 1, exp = 1) =>
  Math.pow(Math.min(1, Math.max(0, (value - min) / (max - min))), exp);

function midiMessages(v, hap) {
  const port = Number(v.midiport);
  const m = { chan: Number(v.midichan ?? 1), port: Number.isInteger(port) && port >= 1 && port <= 8 ? port : 1 };
  let note = v.note;
  if (note === undefined && v.freq !== undefined) note = Math.round(12 * Math.log2(v.freq / 440) + 69);
  if (note === undefined) note = GM[String(v.s ?? '').split(':')[0]];
  if (note === undefined && typeof v.n === 'number') note = v.n;
  if (note !== undefined && !v.__controller) {
    m.note = toMidi(note);
    m.vel = Math.min(1, Math.max(0, (v.gain ?? 1) * (v.velocity ?? v.__midivel ?? 0.9)));
  }
  const map = settings.midimaps.get(v.midimap ?? 'default');
  m.ccs = [];
  if (map)
    for (const key of Object.keys(v)) {
      const entry = map[core.getControlName(key)];
      if (entry) m.ccs.push([entry.ccn, normalize(v[key], entry.min, entry.max, entry.exp)]);
    }
  if (v.ccn !== undefined && v.ccv !== undefined) m.ccs.push([v.ccn, v.ccv]);
  if (v.progNum !== undefined) m.prog = v.progNum;
  if (v.sysexid !== undefined && v.sysexdata !== undefined) m.sysex = [...[v.sysexid].flat(), ...v.sysexdata];
  if (v.nrpnn !== undefined && v.nrpv !== undefined) m.nrpn = [v.nrpnn, v.nrpv];
  if (v.midibend !== undefined) m.bend = v.midibend;
  if (v.miditouch !== undefined) m.touch = v.miditouch;
  const cmd = v.midicmd;
  if (Array.isArray(cmd)) {
    if (cmd[0] === 'progNum') m.prog = cmd[1];
    else if (cmd[0] === 'cc' && cmd.length === 3) m.ccs.push([cmd[1], cmd[2] / 127]);
    else if (cmd[0] === 'sysex' && cmd.length === 3) m.sysex = [...[cmd[1]].flat(), ...cmd[2]];
  } else if (cmd) m.cmd = cmd === 'midiClock' ? 'clock' : cmd;
  return m;
}

// ---- sounds that need JS to run: rendered here, played back by the plugin ----
const ZZFX = ['zzfx', 'z_sine', 'z_sawtooth', 'z_triangle', 'z_square', 'z_tan', 'z_noise'];
const BEATS = [
  '(t%255 >= t/255%255)*255', '(t*(t*8%60 <= 300)|(-t)*(t*4%512 < 256))+t/400', 't', 't*(t >> 10^t)', 't&128', 't&t>>8',
  '((t%255+t%128+t%64+t%32+t%16+t%127.8+t%64.8+t%32.8+t%16.8)/3)', '((t%64+t%63.8+t%64.15+t%64.35+t%63.5)/1.25)',
  '(t&(t>>7)-t)', '(sin(t*PI/128)*127+127)', '((t^t/2+t+64*(sin((t*PI/64)+(t*PI/32768))+64))%128*2)',
  '((t^t/2+t+64*(cos >> 0))%127.85*2)', '((t^t/2+t+64)%128*2)', '(((t * .25)^(t * .25)/100+(t * .25))%128)*2',
  '((t^t/2+t+64)%7 * 24)',
];
const chyx = {
  bitC: (x, y, z) => (x & y ? z : 0),
  br: (x, size = 8) => {
    let r = 0;
    for (let i = 0; i < size; i++) r |= chyx.bitC(x, 1 << i, 1 << (size - (i + 1)));
    return r;
  },
  sinf: (x) => Math.sin((x * Math.PI) / 128),
  cosf: (x) => Math.cos((x * Math.PI) / 128),
  tanf: (x) => Math.tan((x * Math.PI) / 128),
  regG: (t, X) => X.test(t.toString(2)),
};
const mathNames = [...Object.getOwnPropertyNames(Math), 'int', 'window', ...Object.keys(chyx)];
const mathFns = [...Object.getOwnPropertyNames(Math).map((k) => Math[k]), Math.floor, globalThis, ...Object.values(chyx)];
const beatCache = new Map();
const byteBeatFunc = (code) => {
  if (!beatCache.has(code))
    beatCache.set(code, new Function(...mathNames, 't', `return 0,\n${code || 0};`).bind(globalThis, ...mathFns));
  return beatCache.get(code);
};
const freqOf = (v) => Number(v.freq || midiToFreq(toMidi(v.note || 36)));
const MAX_PCM_SECONDS = 10;

function renderPcm(v, onsetSeconds, seconds, sr) {
  if (ZZFX.includes(v.s)) {
    globalThis.__sampleRate = sr;
    const s = v.s.replace('z_', '');
    const attack = v.attack ?? 0, decay = v.decay ?? 0;
    const params = v.zzfx || [
      0.25, v.zrand ?? 0, freqOf(v), attack, Math.max(seconds - attack - decay, 0), v.release ?? 0.1,
      Math.max(['sine', 'triangle', 'sawtooth', 'tan', 'noise'].indexOf(s), 0), s === 'square' ? 0 : v.curve ?? 1,
      v.slide ?? 0, v.deltaSlide ?? 0, v.pitchJump ?? 0, v.pitchJumpTime ?? 0, v.lfo ?? 0, v.znoise ?? 0, v.zmod ?? 0,
      v.zcrush ?? 0, v.zdelay ?? 0, v.sustain ?? 0.8, decay, v.tremolo ?? 0,
    ];
    return Float32Array.from(buildSamples(...params).slice(0, sr * MAX_PCM_SECONDS));
  }
  // bytebeat (byte-beat-processor in superdough/worklets.mjs)
  const n = Number(v.n ?? 0);
  const fn = byteBeatFunc(String(v.byteBeatExpression ?? BEATS[((n % BEATS.length) + BEATS.length) % BEATS.length]));
  const release = Math.max(v.release ?? 0.01, 0.01);
  const frames = Math.min(Math.ceil((seconds + release + 0.01) * sr), sr * MAX_PCM_SECONDS);
  const out = new Float32Array(frames);
  const scale = (256 / sr) * freqOf(v);
  const offset = v.byteBeatStartTime != null ? Math.floor(v.byteBeatStartTime) : 0;
  let t = v.byteBeatStartTime != null ? 0 : Math.floor(onsetSeconds * sr);
  for (let i = 0; i < frames; i++, t++) {
    const signal = (fn(scale * t + offset) & 255) / 127.5 - 1;
    out[i] = Math.min(0.4, Math.max(-0.4, signal * 0.2));
  }
  return out;
}

let pcm = [];
globalThis.__strudelPcm = (i) => pcm[i] ?? new Float32Array(0);

globalThis.__strudelQuery = (begin, end, cps, sampleRate, midiMode) => {
  pcm = [];
  if (!pattern) return '[]';
  const haps = pattern.queryArc(begin, end, { _cps: cps }).filter((h) => h.hasOnset());
  const events = [];
  for (const h of haps) {
    const raw = typeof h.value === 'object' && h.value !== null ? h.value : { note: h.value };
    const e = { b: h.whole.begin.valueOf(), d: h.duration.valueOf() };
    if (raw.__osc) e.o = { ...plain(raw), cycle: e.b, delta: e.d / cps, cps };
    else if (midiMode || raw.__midi) e.m = midiMessages(plain(raw), h);
    else {
      e.v = audioValue(raw);
      if (e.v.s === 'bytebeat' || ZZFX.includes(e.v.s)) {
        e.p = pcm.length;
        pcm.push(renderPcm(e.v, e.b / cps, e.d / cps, sampleRate));
      }
    }
    events.push(e);
  }
  return JSON.stringify(events);
};
