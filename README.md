# Strudel VST

Live-code [Strudel](https://strudel.cc) patterns inside your DAW. Output is either
**Audio** (a C++ port of Strudel's sound engine, superdough) or **MIDI** (notes and controllers out
to another instrument).

- Timing follows the DAW transport: 1 cycle = 1 bar (4 beats). `setcps` is ignored.
- The editor is Strudel's own (CodeMirror) in a WebView2: Ctrl+Enter to update, Ctrl+Space for
  completions with docs, hover for docs, and a parameter hint while typing a call's arguments
  (`.lpf(`...). Side panel: **reference** (572 functions), **sounds**,
  **console** (errors and engine messages), **settings**.
- If evaluation fails, the previous pattern keeps playing.

## Sounds

- Synths: `sine triangle square sawtooth supersaw pulse sbd`, noises `white pink brown crackle`,
  `bytebeat`, ZzFX (`zzfx z_sine ...`), `partials`/`phases`, FM (`fm fmh fmwave fmenv`, 8-operator
  `fmi12...`), vibrato, pitch envelope, `noise` mix.
- Samples come from **your sample folder** (settings → sample folder; remembered across projects and
  sessions in `%APPDATA%\StrudelVST\StrudelVST.settings`). Every sub-folder holding audio files is a
  sound named after it; files in name order are `n` 0, 1, 2... `strudel.json` files are read too, and
  `samples('C:/some/folder')` in code adds a folder for that piece. `bank`, `aliasBank`, `soundAlias`,
  `speed`, `begin/end`, `loop`, `clip`, `cut`, `unit("c")`, pitched samples work. `wt_` sounds are wavetables
  (`wt`, `warp`, `warpmode`, `unison`...).
- Effects: filters (12/24 dB, ladder, envelopes, LFOs), `vowel`, `coarse crush shape distort`,
  `tremolo`, `compressor`, `pan`, `phaser`, `delay`, `room` (generated or `ir` sample), `djf`,
  `duck`, `orbit`, `bus`/`bmod`, `lfo`/`env` modulators, `FX` chains, `stretch`, `transient`,
  `setMaxPolyphony`, `setGainCurve`, `setDefault`.
- The **sounds** tab previews: click a sound to hear it, ‹ › to step through its samples, **stop** to
  cut it, **insert** (or double-click) to put `s("name:n")` in the code.

## Visuals and controls

`pianoroll punchcard spiral pitchwheel wordfall scope fscope spectrum print markcss`, the inline
`_pianoroll()`-style widgets, `slider(...)`, `mousex/mousey`, `keyDown`.

## Blocks

A block is a run of lines between blank lines. **Ctrl+Enter** evaluates the whole document (every
block, replacing what played). **Shift+Enter** evaluates only the block under the cursor: its
patterns replace that block's previous ones, and every other block keeps playing what it last
evaluated, even if you've edited it since (like Tidal). **Ctrl+.** stops the block under the cursor at
the end of the current cycle. `hush()` silences all blocks. A Shift+Enter block can't see `const`s
defined in other blocks (Ctrl+Enter can). When a project reloads, the whole document plays.

## Presets

The **presets** tab saves the editor's code under a name and lists saved presets (click to load and
play, search, delete). Presets are plain `.txt` files in `Documents\Strudel Presets`; **export** saves
a copy anywhere, **import...** copies a text file in. The project still remembers its own code.

## MIDI and OSC

- MIDI out mode (or `.midi()` per pattern in audio mode): `note`, `velocity * gain`, `midichan`,
  `ccn/ccv`, `midimaps`/`midimap`/`defaultmidimap` (objects), `nrpnn/nrpv`, `midibend`, `miditouch`,
  `progNum`, `sysexid/sysexdata`, `midicmd`. Output goes to the plugin's MIDI out; port names are ignored.
- Several MIDI outputs: `.midi(2)` ... `.midi(8)` (or `.midiport(n)`) send to **port n**. Another
  Strudel instance on another track, with its output menu set to **receive midi port n**, outputs
  those notes; in Live, point an instrument track's MIDI From at that track. Port 1 / no number is the
  instance's own MIDI out.
- MIDI in: `midin()` reads CCs sent to the plugin's track.
- `.cue(note, mode)` plays a pattern (a `$:` line, a `stack`, anything) only when that MIDI note comes in
  on the plugin's track: `$: s("bd*4").cue("c3")` toggles on each press, `.cue(60, "hold")` plays while
  the key is held. Any channel. The change is heard from the press on, in sync with the bar.
- `.osc()` sends `/dirt/play` to SuperDirt (`oschost`/`oscport`, default 127.0.0.1:57120).

Not supported: `midikeys`, `edoScale` and `.piano()` (strudel.cc-only extras), loading samples or
midimaps from URLs (`github:`...), phone sensors (they read 0), custom JS sounds (`registerSound`).

## Build (Windows)

    cmake -B build -G "Visual Studio 18 2026" -A x64
    cmake --build build --config Release
    build\engine_test_artefacts\Release\engine_test.exe

Output: `build/StrudelVST_artefacts/Release/VST3/Strudel.vst3` (copy to
`C:\Program Files\Common Files\VST3`) and `.../Standalone/Strudel.exe`.

## Build (macOS)

Needs Xcode (or its command line tools) and CMake 3.28+ (`brew install cmake`):

    cmake -B build -G Xcode
    cmake --build build --config Release
    build/engine_test_artefacts/Release/engine_test

Output (universal arm64 + x86_64): `build/StrudelVST_artefacts/Release/VST3/Strudel.vst3` → `~/Library/Audio/Plug-Ins/VST3`,
`.../AU/Strudel.component` → `~/Library/Audio/Plug-Ins/Components`, and `.../Standalone/Strudel.app`. The editor uses the
system WKWebView. Unsigned builds: run `xattr -dr com.apple.quarantine <plugin>` if a copied build is blocked.

After changing anything in `js/`: `cd js && npm install && npm run build` (extracts docs, bundles
`strudel.bundle.js` for the engine and `ui.bundle.js` for the editor, then runs every reference
example through the engine). CMake downloads JUCE, QuickJS-ng and the WebView2 SDK itself; the
WebView2 runtime ships with Windows 11.

Licence: Strudel is AGPL-3.0, so this plugin is too.
