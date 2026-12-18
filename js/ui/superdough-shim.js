// Stands in for 'superdough' in the editor bundle: @strudel/webaudio's scope/spectrum read analyser
// data from here, and main.js fills it with the plugin's analyser samples (getScope).
export const scopeData = {}; // id -> Float32Array(1024) of recent samples
export const wanted = new Set(); // ids drawn recently; main.js polls the plugin for these

export const analysers = new Proxy(
  {},
  { get: (_, id) => (typeof id === 'string' && !id.startsWith('__') ? { frequencyBinCount: 1024 } : undefined) },
);

const N = 2048;
const win = Float32Array.from({ length: N }, (_, i) => 0.5 - 0.5 * Math.cos((2 * Math.PI * i) / N));
function fftDb(time) {
  const re = new Float64Array(N), im = new Float64Array(N);
  time.forEach((x, i) => (re[i] = x * win[i]));
  for (let i = 1, j = 0; i < N; i++) {
    let bit = N >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) [re[i], re[j], im[i], im[j]] = [re[j], re[i], im[j], im[i]];
  }
  for (let len = 2; len <= N; len <<= 1) {
    const a = (-2 * Math.PI) / len;
    for (let i = 0; i < N; i += len)
      for (let k = 0; k < len / 2; k++) {
        const wr = Math.cos(a * k), wi = Math.sin(a * k), p = i + k, q = p + len / 2;
        const xr = re[q] * wr - im[q] * wi, xi = re[q] * wi + im[q] * wr;
        re[q] = re[p] - xr; im[q] = im[p] - xi; re[p] += xr; im[p] += xi;
      }
  }
  return Float32Array.from({ length: 1024 }, (_, i) => 20 * Math.log10(Math.hypot(re[i], im[i]) / N + 1e-12));
}

export function getAnalyzerData(type = 'time', id = 1) {
  wanted.add(String(id));
  const time = scopeData[String(id)] ?? new Float32Array(1024);
  return type === 'frequency' ? fftDb(time) : time;
}
