// Functions that Strudel's website gets from superdough/@strudel/midi (WebAudio and WebMIDI), redone
// for the plugin. Loaded into both the engine (QuickJS) and the editor so code evaluates the same.
import { Pattern, ref, isPattern, getControlName, signal, noteToMidi } from '@strudel/core';

export const settings = {
  maxPolyphony: 128,
  samplePaths: [], // local folders / strudel.json files from samples('C:/...')
  gainCurve: null,
  defaults: {},
  bankAliases: {},
  soundAliases: {},
  midimaps: new Map(),
};
export const ccValues = {}; // "chan:cc" and "any:cc" -> 0..1, filled from the plugin's MIDI input
export const sliderValues = {};
export const noteState = {}; // midi note -> { held, presses }, filled from the plugin's MIDI input

export function resetSettings() {
  settings.maxPolyphony = 128;
  settings.samplePaths = [];
  settings.gainCurve = null;
  settings.defaults = {};
  settings.bankAliases = {};
  settings.soundAliases = {};
}

const isUrl = (s) => /^(https?:|github:|shabda:|bubo:)/.test(s);

export const scope = {
  // samples: local paths are loaded by the plugin; URLs need a browser, so they're ignored
  samples: async (src, base) => {
    if (typeof src === 'string' && !isUrl(src)) settings.samplePaths.push(src);
    else if (typeof base === 'string' && !isUrl(base) && typeof src === 'object') settings.samplePaths.push(base);
  },
  setMaxPolyphony: (n) => (settings.maxPolyphony = Math.max(1, Number(n) || 128)),
  setGainCurve: (fn) => (settings.gainCurve = fn),
  setDefault: (k, v) => (settings.defaults[k] = v),
  setDefaultValue: (k, v) => (settings.defaults[k] = v),
  setDefaultValues: (o) => Object.assign(settings.defaults, o),
  resetDefaults: () => (settings.defaults = {}),
  resetDefaultValues: () => (settings.defaults = {}),
  setVersionDefaults: (version) => (settings.defaults = version === '1.0' ? { fanchor: 0.5 } : {}),
  setMultiChannelOrbits: () => {},
  aliasBank: async (...args) => {
    args = args.map(first);
    if (args.length === 2) args = [{ [args[0]]: args[1] }];
    if (typeof args[0] === 'string') throw new Error('aliasBank: loading alias files from a URL is not supported in the plugin');
    for (const [bank, alias] of Object.entries(args[0]))
      for (const a of [alias].flat()) settings.bankAliases[String(a).toLowerCase()] = String(bank).toLowerCase();
  },
  soundAlias: (original, alias) => (settings.soundAliases[String(first(alias)).toLowerCase()] = String(first(original)).toLowerCase()),
  // asks the plugin for the length of a sample from the sample folder
  getDuration: async (s, n = 0) => Number(globalThis.__hostCall?.('sampleDuration', JSON.stringify([first(s), n])) || 1),
  // dough is strudel.cc's alternative audio engine; here everything plays through the plugin's engine
  initDough: async () => {},

  // midi
  defaultmidimap: (mapping) => settings.midimaps.set('default', unifyMapping(mapping)),
  midimaps: async (map) => {
    if (typeof map === 'string') throw new Error('midimaps: loading maps from a URL is not supported in the plugin; pass an object');
    Object.entries(map).forEach(([name, m]) => settings.midimaps.set(name, unifyMapping(m)));
  },
  // midin: CC values arrive through the plugin's MIDI input (route a controller to the plugin track)
  midin: async () => (cc, chan) => ref(() => ccValues[`${chan ?? 'any'}:${cc}`] ?? 0),
  midikeys: async () => {
    throw new Error('midikeys is not supported in the plugin yet');
  },
  // the transpiler turns slider(x) into sliderWithID(id, x)
  sliderWithID: (id, value) => {
    sliderValues[id] = value;
    return ref(() => sliderValues[id]);
  },
};
scope.slider = (value) => ref(() => value);
// phone sensors (@strudel/motion): a DAW has none, so they sit at 0
for (const name of ["absoluteOrientationAlpha","absOriA","absOriZ","absoluteOrientationZ","absoluteOrientationBeta","absOriB","absOriX","absoluteOrientationX","absoluteOrientationGamma","absOriG","absOriY","absoluteOrientationY","accelerationX","accX","accelerationY","accY","accelerationZ","accZ","gravityX","gravX","gravityY","gravY","gravityZ","gravZ","orientationAlpha","oriA","oriZ","orientationZ","orientationBeta","oriB","oriX","orientationX","orientationGamma","oriG","oriY","orientationY","rotationAlpha","rotA","rotZ","rotationZ","rotationBeta","rotB","rotX","rotationX","rotationGamma","rotG","rotY","rotationY"]) scope[name] = signal(() => 0);

function first(x) {
  return isPattern(x) ? x.firstCycleValues[0] : x;
}

function unifyMapping(mapping) {
  return Object.fromEntries(
    Object.entries(mapping).map(([key, m]) => [getControlName(key), typeof m === 'number' ? { ccn: m } : m]),
  );
}

// .midi(port, options): marks haps for the plugin's MIDI output. port 1 (or a device name) is this
// instance's own MIDI out; .midi(2)...midi(8) go to Strudel instances set to "receive port N".
// In "midi out" mode every hap is sent anyway (to port 1 unless .midiport() says otherwise).
Pattern.prototype.midi = function (midiport, options = {}) {
  if (isPattern(midiport)) throw new Error('.midi does not accept a pattern for midiport');
  if (typeof midiport === 'object' && midiport !== null) options = { ...midiport, ...options };
  const { midichannel, velocity, gain, midimap, isController } = options;
  return this.withValue((v) => ({
    ...(typeof v === 'object' ? v : { note: v }),
    __midi: 1,
    ...(midiport !== undefined && typeof midiport !== 'object' && v.midiport === undefined ? { midiport } : {}),
    ...(midichannel !== undefined && v.midichan === undefined ? { midichan: midichannel } : {}),
    ...(velocity !== undefined && v.velocity === undefined ? { __midivel: velocity } : {}),
    ...(gain !== undefined && v.gain === undefined ? { gain } : {}),
    ...(midimap !== undefined && v.midimap === undefined ? { midimap } : {}),
    ...(isController ? { __controller: 1 } : {}),
  }));
};

// .cue(note, mode): the pattern plays only when MIDI note `note` comes into the plugin.
// 'toggle' (default): each press starts / stops it. 'hold': plays while the key is held.
Pattern.prototype.cue = function (note, mode = 'toggle') {
  [note, mode] = [first(note), first(mode)];
  const n = typeof note === 'string' ? noteToMidi(note) : Number(note);
  if (!Number.isInteger(n) || n < 0 || n > 127) throw new Error(`cue: ${note} is not a MIDI note`);
  if (mode !== 'toggle' && mode !== 'hold') throw new Error(`cue: mode must be 'toggle' or 'hold', not ${mode}`);
  return this.filterHaps(() => {
    const s = noteState[n];
    return !!s && (mode === 'hold' ? s.held : s.presses % 2 === 1);
  });
};

Pattern.prototype.dough = function () {
  return this;
};

// .osc(): sends haps to SuperCollider/SuperDirt (or anything OSC) from the plugin, as /dirt/play
Pattern.prototype.osc = function () {
  return this.withValue((v) => ({ ...(typeof v === 'object' ? v : { note: v }), __osc: 1 }));
};
