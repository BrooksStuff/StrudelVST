#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_osc/juce_osc.h>
#include "BinaryData.h"
#include "StrudelEngine.h"
#include "Mixer.h"
#include <atomic>
#include <deque>
#include <limits>
#include <mutex>
#include <set>
#include <thread>

static constexpr double beatsPerCycle = 4.0;   // 1 Strudel cycle = 1 bar of 4/4 at the DAW tempo
static constexpr double chunksPerCycle = 16.0; // worker queries grid-aligned 1/16-cycle chunks (cheap for Strudel's fractions)
static constexpr double lookaheadCycles = 0.25;
static constexpr double maxLateCycles = 0.1; // how late an event may still start (after a MIDI note re-query)

static const char* defaultCode = R"($: s("bd*4, [- sd]*2, hh*8")
$: note("<c2 eb2 g1 bb1>*8").s("sawtooth").lpf(800).lpenv(2).room(.3)
)";

struct Event
{
    double onset = 0, duration = 0;
    std::unique_ptr<sd::Voice> voice;
    std::vector<juce::MidiMessage> midi;
    int noteOffNote = -1, noteOffChannel = 1, port = 1;
    bool late = false; // its onset had passed when the worker queued it
};

// MIDI ports 2..8: a Strudel instance plays .midi(N) patterns into port N; instances set to
// "receive port N" (on other tracks) output them. Shared by every instance in the host process.
constexpr int kMidiPorts = 8;
struct MidiPort
{
    std::mutex lock;
    std::vector<Event> ahead, consumed; // sorted by onset; consumed is freed by the sending worker
};
static MidiPort midiPorts[kMidiPorts + 1];

// Settings shared by every instance and kept between sessions (%APPDATA%/StrudelVST/StrudelVST.settings).
static juce::PropertiesFile& appSettings()
{
    static juce::PropertiesFile file ([]
    {
        juce::PropertiesFile::Options o;
        o.applicationName = "StrudelVST";
        o.folderName = "StrudelVST";
        o.filenameSuffix = ".settings";
        o.osxLibrarySubFolder = "Application Support";
        return o;
    }());
    return file;
}

class StrudelProcessor : public juce::AudioProcessor
{
public:
    StrudelProcessor()
        : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
          apvts (*this, nullptr, "state",
                 { std::make_unique<juce::AudioParameterChoice> (juce::ParameterID { "mode", 1 }, "Output",
                                                                 juce::StringArray { "Audio", "MIDI", "Receive port 2", "Receive port 3", "Receive port 4",
                                                                                     "Receive port 5", "Receive port 6", "Receive port 7", "Receive port 8" }, 0) })
    {
        mode = apvts.getRawParameterValue ("mode");
        sampleFolder = appSettings().getValue ("sampleFolder");
        engine.hostCall = [this] (const std::string& name, const std::string& args) { return hostCall (name, args); };
        setCode (defaultCode);
        worker = std::thread ([this] { workerLoop(); });
    }

    ~StrudelProcessor() override
    {
        stopWorker = true;
        worker.join();
    }

    //==============================================================================
    juce::String setCode (const juce::String& code)
    {
        std::string err, settingsJson;
        {
            std::lock_guard lock (engineLock);
            err = engine.evaluate (code.toStdString());
            settingsJson = engine.settings();
        }
        return afterEvaluate (code, err, settingsJson);
    }

    juce::String evaluateBlock (const juce::String& doc, int from, int to, const juce::String& blocksJson)
    {
        std::string err, settingsJson;
        {
            std::lock_guard lock (engineLock);
            err = engine.evaluateBlock (doc.toStdString(), from, to, blocksJson.toStdString());
            settingsJson = engine.settings();
        }
        return afterEvaluate (doc, err, settingsJson);
    }

    // returns the cycle the blocks stop at, or -1 if the range held no playing block
    double stopBlocks (int from, int to, const juce::String& blocksJson)
    {
        const double at = std::floor (playheadCycle.load()) + 1;
        int n;
        {
            std::lock_guard lock (engineLock);
            n = engine.stopBlocks (from, to, blocksJson.toStdString(), at);
        }
        resetRequested = true;
        return n > 0 ? at : -1;
    }

    juce::String getBlocks()
    {
        std::lock_guard lock (engineLock);
        return engine.blocks();
    }

    juce::String afterEvaluate (const juce::String& code, const std::string& err, const std::string& settingsJson)
    {
        apvts.state.setProperty ("code", code, nullptr); // kept even with an error, like the editor text
        if (! err.empty()) return err;
        auto s = juce::JSON::parse (juce::String (settingsJson));
        maxPolyphony = juce::jlimit (1, sd::kMaxVoices, (int) s.getProperty ("maxPolyphony", 128));
        {
            std::lock_guard lock (miscLock);
            samplePaths.clear();
            if (auto* a = s["samplePaths"].getArray())
                for (auto& p : *a) samplePaths.add (p.toString());
            reportedErrors.clear();
        }
        samplePathsChanged = true;
        resetRequested = true; // re-query ahead so the change is heard right away
        return {};
    }

    juce::String getCode() const { return apvts.state["code"].toString(); }
    double getCycle() const { return playheadCycle; }
    bool isTransportPlaying() const { return transportPlaying; }

    juce::String getSampleFolder() { std::lock_guard lock (miscLock); return sampleFolder; }
    void setSampleFolder (const juce::String& folder)
    {
        {
            std::lock_guard lock (miscLock);
            sampleFolder = folder;
        }
        appSettings().setValue ("sampleFolder", folder);
        appSettings().saveIfNeeded();
        rescan();
    }
    void rescan() { scanRequested = true; }
    int getSoundCount() const { return soundCount; }
    // MIDI notes in, as presses * 2 + held, for the editor's copy of .cue()
    juce::var getNotes() const
    {
        juce::Array<juce::var> out;
        for (size_t i = 0; i < 128; ++i) out.add (notePresses[i] * 2 + (noteHeld[i] ? 1 : 0));
        return out;
    }
    juce::var listSounds()
    {
        juce::Array<juce::var> out;
        for (auto& [name, n] : samples.list()) out.add (juce::Array<juce::var> { juce::String (name), n });
        return out;
    }

    // sound browser: plays one sound now, whatever the transport or the code is doing
    // a new preview cuts the previous one; stopPreview() fades it out
    void preview (const juce::String& name, int n)
    {
        if (! prepared) return;
        auto* v = new juce::DynamicObject();
        v->setProperty ("s", name);
        v->setProperty ("n", n);
        double seconds = 1;
        if (double t = 0; auto buf = samples.load (samples.pick (name.toLowerCase().toStdString(), n, 36, t)))
            seconds = juce::jlimit (0.2, 10.0, (double) buf->length() / buf->sampleRate);
        std::unique_ptr<sd::Voice> voice;
        {
            std::lock_guard build (buildLock); // the worker's voice-building state
            sd::BuildEnv env;
            env.ctx = { sr, 1.0 / sr };
            env.cps = currentBpm / 60.0 / beatsPerCycle;
            env.samples = &samples;
            env.buses = mixer.buses();
            env.noiseCache = &noiseCache;
            env.rng = &rng;
            std::string error;
            voice = sd::buildVoice (juce::var (v), seconds * env.cps, env, error);
            if (! error.empty()) log (error);
        }
        if (! voice) return;
        voice->preview = true;
        std::lock_guard lock (previewLock);
        previewVoice = std::move (voice); // ponytail: replaces an unplayed one; the old voice is freed here, off the audio thread
    }
    void stopPreview()
    {
        { std::lock_guard lock (previewLock); previewVoice.reset(); } // one not started yet never plays
        stopPreviewRequested = true;
    }

    void setSlider (const juce::String& id, double v) { std::lock_guard lock (engineLock); engine.setSlider (id.toStdString(), v); }
    void dispatch (const juce::String& type, const juce::String& json) { std::lock_guard lock (engineLock); engine.dispatch (type.toStdString(), json.toStdString()); }

    juce::var takeLogs()
    {
        std::lock_guard lock (miscLock);
        juce::Array<juce::var> out;
        for (auto& l : logs) out.add (l);
        logs.clear();
        return out;
    }

    // Latest analyser samples for .scope()/._scope()/.spectrum() with the given analyze id.
    juce::var getScope (const juce::String& id)
    {
        const int slot = analyserSlot (id, false);
        if (slot <= 0) return {};
        auto& ring = mixer.scope (slot);
        const int w = ring.write.load (std::memory_order_acquire);
        juce::Array<juce::var> out;
        out.ensureStorageAllocated (1024);
        for (int i = 0; i < 1024; ++i) out.add (ring.data[(size_t) ((w - 1024 + i + sd::kScopeSize) % sd::kScopeSize)]);
        return out;
    }

    juce::AudioProcessorValueTreeState apvts;

    //==============================================================================
    void prepareToPlay (double sampleRate, int) override
    {
        std::lock_guard lock (buildLock); // the worker builds voices for this sample rate
        sr = sampleRate;
        mixer.prepare (sampleRate, convolutionQueue);
        orbitReverbKeys.fill ({});
        noiseCache.clear();
        starts.reserve (2048);
        consumed.reserve (4096);
        for (auto& p : midiPorts) { std::lock_guard l (p.lock); p.consumed.reserve (4096); }
        pendingOffs.reserve (1024);
        pendingOffs.clear();
        midiScratch.ensureSize (4096);
        resetRequested = true;
        prepared = true;
    }

    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi) override
    {
        buffer.clear();
        const int n = buffer.getNumSamples();
        // Host transport; free-running 120 BPM when there is none (standalone app).
        double bpm = 120, ppq = freePpq;
        bool playing = true;
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition())
                if (auto p = pos->getPpqPosition())
                {
                    ppq = *p;
                    bpm = pos->getBpm().orFallback (120.0);
                    playing = pos->getIsPlaying();
                }
        freePpq = ppq + n * bpm / 60.0 / sr;
        currentBpm = bpm;

        const double cyclesPerSample = bpm / 60.0 / beatsPerCycle / sr;
        double c0 = ppq / beatsPerCycle;
        if (std::abs (c0 - lastEnd) < 1e-6)
            c0 = lastEnd; // avoid double-triggering onsets on block edges
        else
            resetRequested = true; // transport jumped (seek, loop): worker re-queries from here
        const double c1 = playing ? c0 + n * cyclesPerSample : c0;
        lastEnd = c1;
        transportPlaying = playing;
        playheadCycle = c1; // the worker keeps looking ahead even while stopped, so the first downbeat is ready

        for (const auto m : midi) // MIDI input: CCs feed midin(), notes feed .cue()
        {
            const auto msg = m.getMessage();
            if (msg.isController())
            {
                ccIn[(size_t) ((msg.getChannel() - 1) * 128 + msg.getControllerNumber())] = msg.getControllerValue() / 127.0f;
                ccDirty = true;
            }
            else if (msg.isNoteOn() || msg.isNoteOff())
            {
                if (msg.isNoteOn()) ++notePresses[(size_t) msg.getNoteNumber()];
                noteHeld[(size_t) msg.getNoteNumber()] = msg.isNoteOn();
                // the worker re-queries from here, so cued events at or after the note aren't lost
                const double at = playing ? c0 + m.samplePosition * cyclesPerSample : c0;
                for (double cur = noteChangeAt.load(); at < cur && ! noteChangeAt.compare_exchange_weak (cur, at);) {}
                notesDirty = true;
            }
        }
        midi.clear();
        const int modeIndex = (int) mode->load(); // 0 audio, 1 midi, 2..8 receive that port
        if (modeIndex != lastMode)
        {
            flushNoteOffs (midi);
            mixer.allOff();
            lastMode = modeIndex;
        }
        MidiPort* receiving = modeIndex >= 2 ? &midiPorts[std::min (modeIndex, kMidiPorts)] : nullptr;
        auto& srcLock = receiving ? receiving->lock : eventsLock;
        auto& srcAhead = receiving ? receiving->ahead : ahead;
        auto& srcConsumed = receiving ? receiving->consumed : consumed;

        // Take the prebuilt events in [c0, c1); the audio thread never runs JS or builds voices.
        starts.clear();
        if (std::unique_lock lock (srcLock, std::try_to_lock); lock.owns_lock())
        {
            size_t k = 0;
            for (; k < srcAhead.size() && srcAhead[k].onset < c1; ++k)
            {
                auto& e = srcAhead[k];
                // late events (queried after a MIDI note changed what plays) start now, unless stale
                if (! playing || (e.onset < c0 && ! (e.late && c0 - e.onset < maxLateCycles))) continue;
                const int off = juce::jlimit (0, n - 1, (int) ((e.onset - c0) / cyclesPerSample));
                if (e.voice) starts.push_back ({ sampleClock + off, std::move (e.voice) });
                for (auto& m : e.midi) midi.addEvent (m, off);
                if (e.noteOffNote >= 0)
                    pendingOffs.push_back ({ sampleClock + off + std::max<juce::int64> (1, (juce::int64) (e.duration / cyclesPerSample) - 1),
                                             e.noteOffChannel, e.noteOffNote });
            }
            for (size_t i = 0; i < k; ++i)
                if (srcConsumed.size() < srcConsumed.capacity()) srcConsumed.push_back (std::move (srcAhead[i])); // freed by a worker
            srcAhead.erase (srcAhead.begin(), srcAhead.begin() + (long) k);
        }

        if (playing)
        {
            // note-offs go before note-ons at the same position so repeated notes retrigger
            midiScratch.clear();
            for (size_t i = 0; i < pendingOffs.size();)
            {
                auto off = pendingOffs[i];
                if (off.time < sampleClock + n)
                {
                    midiScratch.addEvent (juce::MidiMessage::noteOff (off.channel, off.note), (int) std::max<juce::int64> (0, off.time - sampleClock));
                    pendingOffs[i] = pendingOffs.back();
                    pendingOffs.pop_back();
                }
                else ++i;
            }
            if (! midiScratch.isEmpty())
            {
                midiScratch.addEvents (midi, 0, n, 0);
                midi.swapWith (midiScratch);
            }
        }
        else
            flushNoteOffs (midi);

        if (stopPreviewRequested.exchange (false)) mixer.fadePreviews();
        if (std::unique_lock lock (previewLock, std::try_to_lock); lock.owns_lock() && previewVoice)
        {
            mixer.fadePreviews();
            starts.insert (starts.begin(), { sampleClock, std::move (previewVoice) });
        }

        mixer.render (buffer.getWritePointer (0), buffer.getWritePointer (1), n, sampleClock, starts, maxPolyphony);
        sampleClock += n;
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    bool isBusesLayoutSupported (const BusesLayout& l) const override { return l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo(); }
    const juce::String getName() const override { return "Strudel"; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    double getTailLengthSeconds() const override { return 2; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        if (auto xml = apvts.copyState().createXml())
            copyXmlToBinary (*xml, dest);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
        {
            auto tree = juce::ValueTree::fromXml (*xml);
            apvts.replaceState (tree);
            setCode (tree["code"].toString());
        }
    }

private:
    struct NoteOff { juce::int64 time; int channel, note; };

    //==============================================================================
    void workerLoop()
    {
        double queriedUntil = 0, keepFrom = 0, noteFrom = std::numeric_limits<double>::infinity();
        while (! stopWorker)
        {
            if (scanRequested.exchange (false))
            {
                const auto folder = getSampleFolder();
                soundCount = samples.scan (juce::File (folder));
                log (folder.isEmpty() ? juce::String ("no sample folder set: choose one in settings")
                                      : "loaded " + juce::String (soundCount) + " sounds from " + folder);
                samplePathsChanged = true;
            }
            if (samplePathsChanged.exchange (false))
            {
                juce::StringArray paths;
                { std::lock_guard lock (miscLock); paths = samplePaths; }
                for (auto& p : paths)
                    if (juce::File::isAbsolutePath (p)) samples.addFromPath (juce::File (p));
                    else log ("samples('" + p + "'): only absolute local paths work in the plugin");
                soundCount = (int) samples.list().size();
            }
            if (ccDirty.exchange (false))
            {
                std::lock_guard lock (engineLock);
                for (int i = 0; i < 16 * 128; ++i)
                    if (const float v = ccIn[(size_t) i]; v != ccSent[(size_t) i])
                        engine.setCC (i / 128 + 1, i % 128, ccSent[(size_t) i] = v);
            }
            if (notesDirty.exchange (false))
            {
                {
                    std::lock_guard lock (engineLock);
                    for (int i = 0; i < 128; ++i)
                        if (const int v = notePresses[(size_t) i] * 2 + (noteHeld[(size_t) i] ? 1 : 0); v != noteSent[(size_t) i])
                            engine.setNote (i, (noteSent[(size_t) i] = v) & 1, v / 2);
                }
                noteFrom = std::min (noteFrom, noteChangeAt.exchange (std::numeric_limits<double>::infinity()));
                resetRequested = true; // re-query from the note on so cued patterns start / stop with it
            }
            {
                std::lock_guard lock (eventsLock);
                consumed.clear();
            }
            for (auto& p : midiPorts) { std::lock_guard l (p.lock); p.consumed.clear(); }
            mixer.freeDead();

            if (mode->load() >= 2) // receiving another instance's port: this instance's code doesn't play
            {
                if (fedPorts) clearFedPorts();
                std::this_thread::sleep_for (std::chrono::milliseconds (5));
                resetRequested = true;
                continue;
            }

            if (! prepared) // voices need the sample rate and the mixer's orbits
            {
                std::this_thread::sleep_for (std::chrono::milliseconds (5));
                continue;
            }
            const double now = playheadCycle;
            if (resetRequested.exchange (false))
            {
                {
                    std::lock_guard lock (eventsLock);
                    ahead.clear();
                }
                clearFedPorts();
                keepFrom = std::max (std::min (now, noteFrom - 1e-4), now - maxLateCycles); // 1e-4: a note on the beat may land a hair after it
                noteFrom = std::numeric_limits<double>::infinity();
                queriedUntil = std::floor (keepFrom * chunksPerCycle) / chunksPerCycle;
            }
            if (queriedUntil >= now + lookaheadCycles)
            {
                std::this_thread::sleep_for (std::chrono::milliseconds (2));
                continue;
            }

            std::vector<Event> chunk;
            {
                std::lock_guard build (buildLock);
                const double cps = currentBpm / 60.0 / beatsPerCycle;
                std::string json, logJson;
                std::map<int, std::vector<float>> pcm;
                {
                    std::lock_guard lock (engineLock);
                    json = engine.query (queriedUntil, queriedUntil + 1.0 / chunksPerCycle, cps, sr, (int) mode->load() == 1);
                    for (int i = 0; json.find ("\"p\":" + std::to_string (i) + "}") != std::string::npos; ++i)
                        pcm[i] = engine.pcm (i);
                    logJson = engine.logs();
                }
                if (auto l = juce::JSON::parse (juce::String (logJson)); auto* a = l.getArray())
                    for (auto& m : *a) log (m.toString());
                auto events = juce::JSON::parse (juce::String::fromUTF8 (json.data(), (int) json.size()));
                if (auto* a = events.getArray())
                    for (auto& e : *a)
                        chunk.push_back (makeEvent (e, cps, pcm));
            }
            queriedUntil += 1.0 / chunksPerCycle;
            std::stable_sort (chunk.begin(), chunk.end(), [] (auto& a, auto& b) { return a.onset < b.onset; });
            if (resetRequested) continue; // a reset arrived mid-query: this chunk is stale
            const double played = playheadCycle; // the audio thread is past this
            for (auto& e : chunk)
            {
                if (e.onset < keepFrom) continue;
                e.late = e.onset < played;
                if (e.port > 1)
                {
                    auto& p = midiPorts[std::min (e.port, kMidiPorts)];
                    std::lock_guard lock (p.lock);
                    // several senders may feed one port: keep it sorted
                    p.ahead.insert (std::upper_bound (p.ahead.begin(), p.ahead.end(), e.onset, [] (double t, const Event& x) { return t < x.onset; }),
                                    std::move (e));
                    fedPorts |= 1u << e.port;
                }
                else
                {
                    std::lock_guard lock (eventsLock);
                    ahead.push_back (std::move (e));
                }
            }
        }
        clearFedPorts();
    }

    // drops this instance's not-yet-played events from the ports it feeds (on reset / code change)
    void clearFedPorts()
    {
        for (int i = 2; i <= kMidiPorts; ++i)
            if (fedPorts & (1u << i))
            {
                std::lock_guard lock (midiPorts[i].lock);
                midiPorts[i].ahead.clear(); // ponytail: also drops other senders' events on that port until their next chunk
            }
        fedPorts = 0;
    }

    Event makeEvent (const juce::var& e, double cps, std::map<int, std::vector<float>>& pcm)
    {
        Event ev;
        ev.onset = e["b"];
        ev.duration = e["d"];
        if (e.hasProperty ("o")) sendOsc (e["o"], ev.onset);
        else if (e.hasProperty ("m")) makeMidi (e["m"], ev);
        else if (e.hasProperty ("v"))
        {
            sd::BuildEnv env;
            env.ctx = { sr, 1.0 / sr };
            env.cps = cps;
            env.cycle = ev.onset;
            env.samples = &samples;
            env.buses = mixer.buses();
            env.noiseCache = &noiseCache;
            env.rng = &rng;
            if (e.hasProperty ("p")) env.pcm = &pcm[(int) e["p"]];
            std::string error;
            ev.voice = sd::buildVoice (e["v"], ev.duration / cps, env, error);
            if (! error.empty() && reportedErrors.insert (error).second) log (error);
            if (ev.voice)
            {
                if (e["v"].hasProperty ("analyze")) ev.voice->analyze = analyserSlot (e["v"]["analyze"].toString(), true);
                if (ev.voice->room > 0) updateReverb (*ev.voice);
            }
        }
        return ev;
    }

    // superdough reverbs regenerate only when their parameters change (superdoughoutput.mjs getReverb)
    void updateReverb (const sd::Voice& v)
    {
        const double size = v.roomsize.value_or (2), fade = v.roomfade.value_or (0.1), lp = v.roomlp.value_or (15000), dim = v.roomdim.value_or (1000);
        const auto key = juce::String (size) + "|" + juce::String (fade) + "|" + juce::String (lp) + "|" + juce::String (dim) + "|"
                         + v.roomIr.getFullPathName() + "|" + juce::String (v.irspeed) + "|" + juce::String (v.irbegin);
        if (! mixer.orbit (v.orbit).reverb) return;
        auto& last = orbitReverbKeys[(size_t) sd::mod (v.orbit, sd::kNumOrbits)];
        if (last == key) return;
        last = key;
        juce::AudioBuffer<float> ir;
        if (v.roomIr != juce::File())
            if (auto buf = samples.load (v.roomIr))
            {
                // reverb.mjs adjustLength: speed and begin offset, cut to roomsize seconds
                const int len = std::max (1, (int) (size * sr));
                ir.setSize (2, len);
                ir.clear();
                const double step = std::abs (v.irspeed) * buf->sampleRate / sr;
                const double start = v.irbegin * (double) buf->length();
                for (int i = 0; i < len; ++i)
                {
                    const auto k = (size_t) (start + i * step);
                    if (k >= buf->length()) break;
                    for (int c = 0; c < 2; ++c) ir.setSample (c, i, buf->ch[c][v.irspeed < 0 ? buf->length() - 1 - k : k]);
                }
            }
        if (ir.getNumSamples() == 0) ir = sd::generateReverb (sr, size, fade, lp, dim, rng);
        mixer.orbit (v.orbit).reverb->loadImpulseResponse (std::move (ir), sr, juce::dsp::Convolution::Stereo::yes,
                                                           juce::dsp::Convolution::Trim::no, juce::dsp::Convolution::Normalise::no);
    }

    // @strudel/midi's messages, built on the worker (MidiMessage can allocate)
    void makeMidi (const juce::var& m, Event& ev)
    {
        const int ch = juce::jlimit (1, 16, (int) m.getProperty ("chan", 1));
        ev.port = juce::jlimit (1, kMidiPorts, (int) m.getProperty ("port", 1));
        auto u7 = [] (double x) { return juce::jlimit (0, 127, (int) std::round (x)); };
        if (auto* ccs = m["ccs"].getArray())
            for (auto& cc : *ccs) ev.midi.push_back (juce::MidiMessage::controllerEvent (ch, u7 (cc[0]), u7 ((double) cc[1] * 127)));
        if (m.hasProperty ("prog")) ev.midi.push_back (juce::MidiMessage::programChange (ch, u7 (m["prog"])));
        if (auto* sx = m["sysex"].getArray())
        {
            std::vector<juce::uint8> bytes;
            for (auto& b : *sx) bytes.push_back ((juce::uint8) ((int) b & 0x7f));
            ev.midi.push_back (juce::MidiMessage::createSysExMessage (bytes.data(), (int) bytes.size()));
        }
        if (auto* nrpn = m["nrpn"].getArray(); nrpn && nrpn->size() == 2)
        {
            const auto& nn = nrpn->getReference (0);
            const int num = nn.isArray() ? ((int) nn[0] << 7) | (int) nn[1] : (int) nn;
            const int val = (int) nrpn->getReference (1);
            for (auto [cc, v] : { std::pair { 99, num >> 7 }, { 98, num & 127 }, { 6, val >> 7 }, { 38, val & 127 } })
                ev.midi.push_back (juce::MidiMessage::controllerEvent (ch, cc, v & 127));
        }
        if (m.hasProperty ("bend")) ev.midi.push_back (juce::MidiMessage::pitchWheel (ch, juce::jlimit (0, 16383, (int) std::round (((double) m["bend"] + 1) * 8191.5))));
        if (m.hasProperty ("touch")) ev.midi.push_back (juce::MidiMessage::channelPressureChange (ch, u7 ((double) m["touch"] * 127)));
        const auto cmd = m["cmd"].toString();
        if (cmd == "clock") ev.midi.push_back (juce::MidiMessage::midiClock());
        else if (cmd == "start") ev.midi.push_back (juce::MidiMessage::midiStart());
        else if (cmd == "stop") ev.midi.push_back (juce::MidiMessage::midiStop());
        else if (cmd == "continue") ev.midi.push_back (juce::MidiMessage::midiContinue());
        if (m.hasProperty ("note"))
        {
            const int note = u7 (m["note"]);
            ev.midi.push_back (juce::MidiMessage::noteOn (ch, note, (juce::uint8) juce::jlimit (1, 127, u7 ((double) m["vel"] * 127))));
            ev.noteOffNote = note;
            ev.noteOffChannel = ch;
        }
    }

    // @strudel/osc: /dirt/play with key/value pairs, timestamped so SuperDirt plays it on time.
    void sendOsc (const juce::var& o, double onset)
    {
        const auto host = o.getProperty ("oschost", "127.0.0.1").toString();
        const int port = (int) o.getProperty ("oscport", 57120);
        if (host != oscHost || port != oscPort)
        {
            oscHost = host;
            oscPort = port;
            oscOk = osc.connect (host, port);
            if (! oscOk) log ("osc: cannot send to " + host + ":" + juce::String (port));
        }
        if (! oscOk || ! transportPlaying) return;
        juce::OSCMessage msg ("/dirt/play");
        if (auto* obj = o.getDynamicObject())
            for (auto& [k, v] : obj->getProperties())
            {
                const auto key = k.toString();
                if (key.startsWith ("__") || key == "oschost" || key == "oscport" || v.isObject() || v.isArray()) continue;
                msg.addString (key);
                if (v.isString()) msg.addString (v.toString());
                else if (v.isInt() || v.isInt64() || v.isBool()) msg.addInt32 ((int) v);
                else msg.addFloat32 ((float) (double) v);
            }
        const double cps = std::max (1e-6, currentBpm / 60.0 / beatsPerCycle);
        const double delay = std::max (0.0, (onset - playheadCycle) / cps);
        juce::OSCBundle bundle (juce::OSCTimeTag (juce::Time::getCurrentTime() + juce::RelativeTime (delay + 0.1)));
        bundle.addElement (msg);
        osc.send (bundle);
    }

    int analyserSlot (const juce::String& id, bool create)
    {
        std::lock_guard lock (miscLock);
        if (auto it = analysers.find (id); it != analysers.end()) return it->second;
        if (! create) return 0;
        const int slot = (int) analysers.size() % sd::kNumAnalysers + 1;
        analysers[id] = slot;
        return slot;
    }

    std::string hostCall (const std::string& name, const std::string& args)
    {
        if (name != "sampleDuration") return {};
        auto a = juce::JSON::parse (juce::String (args));
        double transpose = 0;
        auto file = samples.pick (a[0].toString().toLowerCase().toStdString(), (double) a[1], 36, transpose);
        auto buf = samples.load (file); // runs during evaluate: the folder must already be scanned
        return buf ? std::to_string ((double) buf->length() / buf->sampleRate) : std::string();
    }

    void log (const juce::String& s)
    {
        if (s.isEmpty()) return;
        std::lock_guard lock (miscLock);
        if (logs.size() < 200) logs.push_back (s);
    }

    void flushNoteOffs (juce::MidiBuffer& midi)
    {
        for (auto& off : pendingOffs)
            midi.addEvent (juce::MidiMessage::noteOff (off.channel, off.note), 0);
        pendingOffs.clear();
    }

    StrudelEngine engine { BinaryData::strudel_bundle_js, (size_t) BinaryData::strudel_bundle_jsSize };
    SampleLibrary samples;
    sd::Mixer mixer;
    juce::dsp::ConvolutionMessageQueue convolutionQueue;
    std::map<std::string, std::shared_ptr<const std::vector<float>>> noiseCache;
    sd::Rng rng;
    std::array<juce::String, sd::kNumOrbits> orbitReverbKeys;
    juce::OSCSender osc;
    juce::String oscHost;
    int oscPort = 0;
    bool oscOk = false;

    std::mutex engineLock, eventsLock, buildLock, miscLock, previewLock;
    std::unique_ptr<sd::Voice> previewVoice;
    std::vector<Event> ahead, consumed; // ahead: sorted by onset, filled by the worker, consumed by processBlock
    std::vector<sd::Mixer::Pending> starts;
    juce::String sampleFolder;
    juce::StringArray samplePaths;
    std::deque<juce::String> logs;
    std::set<std::string> reportedErrors;
    std::map<juce::String, int> analysers;
    std::array<std::atomic<float>, 16 * 128> ccIn {};
    std::array<float, 16 * 128> ccSent {};
    std::array<std::atomic<int>, 128> notePresses {};
    std::array<std::atomic<bool>, 128> noteHeld {};
    std::array<int, 128> noteSent {}; // worker only: presses * 2 + held, as last sent to JS
    std::atomic<double> noteChangeAt { std::numeric_limits<double>::infinity() }; // earliest unhandled note on/off, in cycles

    std::atomic<double> playheadCycle { 0 }, currentBpm { 120 };
    double sr = 44100;
    std::atomic<int> maxPolyphony { 128 }, soundCount { 0 };
    std::atomic<bool> resetRequested { true }, stopWorker { false }, transportPlaying { false }, scanRequested { true },
        samplePathsChanged { false }, ccDirty { false }, notesDirty { false }, prepared { false }, stopPreviewRequested { false };
    std::thread worker; // started in the constructor body, after every member exists
    std::atomic<float>* mode = nullptr;
    std::vector<NoteOff> pendingOffs;
    juce::MidiBuffer midiScratch;
    juce::int64 sampleClock = 0;
    double freePpq = 0, lastEnd = -1;
    int lastMode = 0;
    unsigned fedPorts = 0; // worker only
};

//==============================================================================
// The editor is Strudel's own web UI (js/ui) in a WebView2, talking to the processor through native functions.
class StrudelEditor : public juce::AudioProcessorEditor
{
public:
    explicit StrudelEditor (StrudelProcessor& p) : AudioProcessorEditor (p), proc (p)
    {
        addAndMakeVisible (browser);
        browser.goToURL (WBC::getResourceProviderRoot());
        setResizable (true, true);
        setSize (1100, 700);
    }

    void resized() override { browser.setBounds (getLocalBounds()); }

private:
    using WBC = juce::WebBrowserComponent;

    static std::optional<WBC::Resource> serve (const juce::String& url)
    {
        auto make = [] (const char* data, int size, const char* mime)
        {
            auto* b = reinterpret_cast<const std::byte*> (data);
            return WBC::Resource { std::vector<std::byte> (b, b + size), mime };
        };
        if (url == "/" || url == "/index.html") return make (BinaryData::index_html, BinaryData::index_htmlSize, "text/html; charset=utf-8");
        if (url == "/ui.bundle.js")             return make (BinaryData::ui_bundle_js, BinaryData::ui_bundle_jsSize, "text/javascript");
        return std::nullopt;
    }

    juce::var state() const
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("code", proc.getCode());
        o->setProperty ("cycle", proc.getCycle());
        o->setProperty ("playing", proc.isTransportPlaying());
        o->setProperty ("mode", (int) proc.apvts.getRawParameterValue ("mode")->load());
        o->setProperty ("logs", proc.takeLogs());
        o->setProperty ("sampleFolder", proc.getSampleFolder());
        o->setProperty ("soundCount", proc.getSoundCount());
        o->setProperty ("notes", proc.getNotes());
        return o;
    }

    void chooseFolder (WBC::NativeFunctionCompletion done)
    {
        chooser = std::make_unique<juce::FileChooser> ("Choose your sample folder", juce::File (proc.getSampleFolder()));
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                              [this, done] (const juce::FileChooser& fc)
                              {
                                  if (fc.getResult() != juce::File()) proc.setSampleFolder (fc.getResult().getFullPathName());
                                  done (proc.getSampleFolder());
                              });
    }

    // Presets: the editor's code as plain .txt files in Documents/Strudel Presets.
    static juce::File presetDir()
    {
        auto d = juce::File::getSpecialLocation (juce::File::userDocumentsDirectory).getChildFile ("Strudel Presets");
        d.createDirectory();
        return d;
    }
    static juce::File presetFile (const juce::String& name)
    {
        return presetDir().getChildFile (juce::File::createLegalFileName (name.trim()) + ".txt");
    }
    static juce::var listPresets()
    {
        auto files = presetDir().findChildFiles (juce::File::findFiles, false, "*.txt");
        files.sort();
        juce::Array<juce::var> names;
        for (auto& f : files) names.add (f.getFileNameWithoutExtension());
        return names;
    }

    void exportPreset (const juce::String& name, const juce::String& code, WBC::NativeFunctionCompletion done)
    {
        chooser = std::make_unique<juce::FileChooser> ("Export preset as text", presetDir().getChildFile (presetFile (name).getFileName()), "*.txt");
        chooser->launchAsync (juce::FileBrowserComponent::saveMode | juce::FileBrowserComponent::warnAboutOverwriting,
                              [code, done] (const juce::FileChooser& fc)
                              {
                                  auto f = fc.getResult();
                                  done (f != juce::File() && f.replaceWithText (code) ? f.getFullPathName() : juce::String());
                              });
    }

    // copies a text file into the preset folder; returns its preset name
    void importPreset (WBC::NativeFunctionCompletion done)
    {
        chooser = std::make_unique<juce::FileChooser> ("Import a preset", juce::File::getSpecialLocation (juce::File::userDocumentsDirectory), "*.txt;*.strudel;*.js");
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [done] (const juce::FileChooser& fc)
                              {
                                  auto f = fc.getResult();
                                  if (! f.existsAsFile()) return done ({});
                                  auto dest = presetFile (f.getFileNameWithoutExtension());
                                  if (dest != f) dest = dest.getNonexistentSibling (false), dest.replaceWithText (f.loadFileAsString());
                                  done (dest.getFileNameWithoutExtension());
                              });
    }

    StrudelProcessor& proc;
    std::unique_ptr<juce::FileChooser> chooser;
    WBC browser { WBC::Options {}
                      .withBackend (WBC::Options::Backend::webview2)
                      // the host's folder is often read-only, so keep WebView2's profile (and the editor settings) in AppData
                      .withWinWebView2Options (WBC::Options::WinWebView2 {}.withUserDataFolder (
                          juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("StrudelVST")))
                      .withNativeIntegrationEnabled()
                      .withResourceProvider (serve)
                      .withNativeFunction ("evaluate", [this] (auto& args, auto done) { done (proc.setCode (args[0].toString())); })
                      .withNativeFunction ("evaluateBlock", [this] (auto& args, auto done)
                                           { done (proc.evaluateBlock (args[0].toString(), args[1], args[2], args[3].toString())); })
                      .withNativeFunction ("stopBlocks", [this] (auto& args, auto done) { done (proc.stopBlocks (args[0], args[1], args[2].toString())); })
                      .withNativeFunction ("getBlocks", [this] (auto&, auto done) { done (proc.getBlocks()); })
                      .withNativeFunction ("getState", [this] (auto&, auto done) { done (state()); })
                      .withNativeFunction ("setMode", [this] (auto& args, auto done)
                                           {
                                               auto* param = proc.apvts.getParameter ("mode");
                                               param->setValueNotifyingHost (param->convertTo0to1 ((float) (int) args[0]));
                                               done ({});
                                           })
                      .withNativeFunction ("setSlider", [this] (auto& args, auto done) { proc.setSlider (args[0].toString(), args[1]); done ({}); })
                      .withNativeFunction ("dispatch", [this] (auto& args, auto done) { proc.dispatch (args[0].toString(), args[1].toString()); done ({}); })
                      .withNativeFunction ("getScope", [this] (auto& args, auto done) { done (proc.getScope (args[0].toString())); })
                      .withNativeFunction ("chooseSampleFolder", [this] (auto&, auto done) { chooseFolder (std::move (done)); })
                      .withNativeFunction ("setSampleFolder", [this] (auto& args, auto done) { proc.setSampleFolder (args[0].toString()); done ({}); })
                      .withNativeFunction ("rescanSamples", [this] (auto&, auto done) { proc.rescan(); done ({}); })
                      .withNativeFunction ("listSounds", [this] (auto&, auto done) { done (proc.listSounds()); })
                      .withNativeFunction ("preview", [this] (auto& args, auto done) { proc.preview (args[0].toString(), args[1]); done ({}); })
                      .withNativeFunction ("stopPreview", [this] (auto&, auto done) { proc.stopPreview(); done ({}); })
                      .withNativeFunction ("listPresets", [] (auto&, auto done) { done (listPresets()); })
                      .withNativeFunction ("loadPreset", [] (auto& args, auto done) { done (presetFile (args[0].toString()).loadFileAsString()); })
                      .withNativeFunction ("savePreset", [] (auto& args, auto done)
                                           {
                                               auto f = presetFile (args[0].toString());
                                               done (f.getFileNameWithoutExtension().isNotEmpty() && f.replaceWithText (args[1].toString())
                                                         ? f.getFileNameWithoutExtension() : juce::String());
                                           })
                      .withNativeFunction ("presetExists", [] (auto& args, auto done) { done (presetFile (args[0].toString()).existsAsFile()); })
                      .withNativeFunction ("deletePreset", [] (auto& args, auto done) { done (presetFile (args[0].toString()).deleteFile()); })
                      .withNativeFunction ("exportPreset", [this] (auto& args, auto done) { exportPreset (args[0].toString(), args[1].toString(), std::move (done)); })
                      .withNativeFunction ("importPreset", [this] (auto&, auto done) { importPreset (std::move (done)); })
                      .withNativeFunction ("showPresetFolder", [] (auto&, auto done) { presetDir().startAsProcess(); done ({}); }) };
};

juce::AudioProcessorEditor* StrudelProcessor::createEditor() { return new StrudelEditor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new StrudelProcessor(); }
