// Smoke test: load the engine bundle like QuickJS would (plain script), then evaluate and query
// every example from the reference docs. Lists the ones that fail. Exit code 1 on core failures.
import fs from 'fs';
(0, eval)(fs.readFileSync(new URL('./strudel.bundle.js', import.meta.url), 'utf8'));
const docs = JSON.parse(fs.readFileSync(new URL('./ui/docs.json', import.meta.url), 'utf8'));

const q = (b = 0, e = 1, midi = false) => JSON.parse(__strudelQuery(b, e, 0.5, 48000, midi));
let fails = 0;

// parameter hints (ui/call-at.mjs)
const { callAt } = await import('./ui/call-at.mjs');
const hint = (t) => JSON.stringify(callAt(t));
for (const [t, want] of [
  ['s("bd").lpf(', '{"name":"lpf","arg":0}'],
  ['euclid(3, ', '{"name":"euclid","arg":1}'],
  ['euclid("<3, 5>", [1,2], ', '{"name":"euclid","arg":2}'],
  ['note("c").slow(2).fast(', '{"name":"fast","arg":0}'],
  ['x(1, // a, b\n', '{"name":"x","arg":1}'],
  ['s("bd").lpf(200)', undefined],
])
  if (hint(t) !== want) (fails++, console.log('FAIL callAt', JSON.stringify(t), hint(t)));
const must = async (code, test) => {
  const err = await __strudelEval(code);
  const ok = !err && test(q());
  if (!ok) (fails++, console.log('FAIL', JSON.stringify(code), err));
};
await must('note("c3 e3 g3").s("sawtooth")', (ev) => ev.length === 3 && ev[1].v.note === 52 && ev[1].v.s === 'sawtooth');
await must('note("c e").s("sine").lfo({ c: "cutoff", r: 2 })', (ev) => Array.isArray(ev[0].v.lfo) && ev[0].v.lfo.length === 1);
await must('s("bytebeat:3")', (ev) => ev[0].p === 0 && __strudelPcm(0).length > 1000);
await must('s("z_sine")', (ev) => __strudelPcm(0).length > 100);
await must('note("c3").ccn(74).ccv(0.5).midi()', (ev) => ev[0].m.note === 48 && ev[0].m.ccs[0][0] === 74);
await must('setMaxPolyphony(8); aliasBank("RolandTR909", "tr9"); s("bd").bank("tr9")', (ev) => ev[0].v.s === 'rolandtr909_bd' && JSON.parse(__strudelSettings()).maxPolyphony === 8);
await must("samples('C:/my/samples'); s('x')", () => JSON.parse(__strudelSettings()).samplePaths[0] === 'C:/my/samples');
await must('n(slider(3, 0, 7)).scale("C:major")', (ev) => ev.length === 1);
await must('s("bd*4")._scope()', (ev) => typeof ev[0].v.analyze === 'string');
await must('note(mousex.range(40, 80).segment(1))', (ev) => ev[0].v.note === 40);
__strudelDispatch('mousemove', { clientX: 1, clientY: 0 });
console.log('mouse ->', q()[0].v.note);
await must('s("bd*4").cue("c3")', (ev) => ev.length === 0);
__strudelSetNote(48, true, 1);
await must('s("bd*4").cue("c3")', (ev) => ev.length === 4);
await must('s("bd*4").cue(48, "hold")', (ev) => ev.length === 4);
__strudelSetNote(48, false, 1);
await must('stack(s("bd*4"), s("hh")).cue(48, "hold")', (ev) => ev.length === 0);
await must('s("bd*4").cue(48)', (ev) => ev.length === 4);
__strudelSetNote(48, true, 2);
await must('$: s("bd*4").cue(48)\n$: s("hh")', (ev) => ev.length === 1);
if ((await __strudelEval('note("c3".oops')) === '') (fails++, console.log('FAIL syntax error not reported'));

// every reference example
const failed = [];
for (const d of docs)
  for (const ex of d.examples) {
    const err = await __strudelEval(ex);
    let qerr = '';
    if (!err) try { q(0, 1); } catch (e) { qerr = String(e.message || e); }
    if (err || qerr) failed.push(`${d.name}: ${(err || qerr).split('\n')[0]}`);
  }
console.log(`reference examples failing: ${failed.length}`);
console.log([...new Set(failed)].join('\n'));
// blocks: Shift+Enter replaces one block, Ctrl+. stops one at a cycle
{
  const doc = '$: s("bd*2")\n\n$: s("hh*4")\n';
  const names = (b = 0, e = 1) => q(b, e).map((x) => x.v.s).sort().join(' ');
  const check = (what, got, want) => {
    if (got !== want) { console.log(`FAIL blocks ${what}: ${got} != ${want}`); fails++; }
  };
  check('full eval', (await __strudelEval(doc), names()), 'bd bd hh hh hh hh');
  let blocks = __strudelBlocks();
  const doc2 = '$: s("bd*2")\n\n$: s("cp")\n';
  const at = doc2.indexOf('$: s("cp")');
  check('block eval', (await __strudelEvalBlock(doc2, at, at + 10, blocks), names()), 'bd bd cp');
  blocks = __strudelBlocks();
  check('block ids', JSON.parse(blocks).length + '', '2');
  // an unevaluated edit in block 1 must not play
  const doc3 = '$: s("sd*2")\n\n$: s("cp")\n';
  check('other block untouched', (await __strudelEvalBlock(doc3, at, at + 10, blocks), names()), 'bd bd cp');
  blocks = __strudelBlocks();
  __strudelStopBlocks(0, 3, blocks, 1);
  check('stop: rest of cycle', names(0, 1), 'bd bd cp');
  check('stop: next cycle', names(1, 2), 'cp');
  const bad = '$: s("bd*2")\n\n$: s(\n';
  const err = await __strudelEvalBlock(bad, bad.indexOf('$: s(\n'), bad.length - 1, __strudelBlocks());
  check('syntax error reported', String(!!err), 'true');
  check('after error', names(1, 2), 'cp');
}

process.exit(fails ? 1 : 0);
