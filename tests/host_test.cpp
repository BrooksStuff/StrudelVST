// Loads the built VST3 several times in one process (like a DAW with several Strudel tracks) and
// checks every instance makes sound while the transport plays.
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>
#include <cstdio>

struct Transport : juce::AudioPlayHead
{
    double ppq = 0, bpm = 120;
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p;
        p.setPpqPosition (ppq);
        p.setBpm (bpm);
        p.setIsPlaying (true);
        p.setTimeInSeconds (ppq * 60 / bpm);
        return p;
    }
};

// Replaces the "code" property inside a hosted Strudel's state (JUCE VST3 host XML -> IComponent
// base64 -> the plugin's copyXmlToBinary block, followed by any wrapper data).
static void setCode (juce::AudioPluginInstance& p, const juce::String& code)
{
    juce::MemoryBlock state;
    p.getStateInformation (state);
    auto host = juce::AudioProcessor::getXmlFromBinary (state.getData(), (int) state.getSize());
    auto* comp = host ? host->getChildByName ("IComponent") : nullptr;
    if (! comp) { std::printf ("unexpected host state\n"); std::exit (1); }
    juce::MemoryBlock blob;
    blob.fromBase64Encoding (comp->getAllSubText().trim());
    auto xml = juce::AudioProcessor::getXmlFromBinary (blob.getData(), (int) blob.getSize());
    if (! xml) { std::printf ("unexpected plugin state\n"); std::exit (1); }
    const auto oldSize = 8 + (size_t) juce::ByteOrder::littleEndianInt (blob.begin() + 4) + 1;
    xml->setAttribute ("code", code);
    juce::MemoryBlock fresh;
    juce::AudioProcessor::copyXmlToBinary (*xml, fresh);
    if (blob.getSize() > oldSize) fresh.append (blob.begin() + oldSize, blob.getSize() - oldSize);
    comp->deleteAllTextElements();
    comp->addTextElement (fresh.toBase64Encoding());
    juce::MemoryBlock out;
    juce::AudioProcessor::copyXmlToBinary (*host, out);
    p.setStateInformation (out.getData(), (int) out.getSize());
}

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    const juce::String path = argc > 1 ? argv[1] : "build/StrudelVST_artefacts/Release/VST3/Strudel.vst3";
    // [0] and [1] alone, then both as two $: blocks, then as stack() for reference; argv[2..3] override
    juce::String one = argc > 2 ? argv[2] : "note(\"c2*4\").s(\"sawtooth\")", two = argc > 3 ? argv[3] : "note(\"c5*8\").s(\"square\")";
    const juce::StringArray codes { "$: " + one, "$: " + two, "$: " + one + "\n$: " + two, "stack(" + one + ", " + two + ")" };
    const int count = codes.size();
    juce::VST3PluginFormat fmt;
    juce::OwnedArray<juce::PluginDescription> descs;
    fmt.findAllTypesForFile (descs, path);
    if (descs.isEmpty()) { std::printf ("no plugin at %s\n", path.toRawUTF8()); return 1; }

    constexpr double sr = 48000;
    constexpr int block = 512;
    juce::OwnedArray<juce::AudioPluginInstance> plugins;
    Transport transport;
    for (int i = 0; i < count; ++i)
    {
        juce::String err;
        auto p = fmt.createInstanceFromDescription (*descs[0], sr, block, err);
        if (! p) { std::printf ("instance %d: %s\n", i, err.toRawUTF8()); return 1; }
        p->setPlayHead (&transport);
        p->prepareToPlay (sr, block);
        setCode (*p, codes[i]);
        plugins.add (p.release());
    }

    std::vector<float> peak ((size_t) count);
    std::vector<double> energy ((size_t) count);
    juce::AudioBuffer<float> buf (2, block);
    juce::MidiBuffer midi;
    for (int b = 0; b < (int) (6 * sr / block); ++b) // 6 s: 3 bars at 120 BPM
    {
        for (int i = 0; i < count; ++i)
        {
            buf.clear();
            midi.clear();
            plugins[i]->processBlock (buf, midi);
            if (b * block > sr) {
                peak[(size_t) i] = std::max (peak[(size_t) i], buf.getMagnitude (0, block));
                energy[(size_t) i] += buf.getRMSLevel (0, 0, block) * buf.getRMSLevel (0, 0, block);
            }
        }
        transport.ppq += block / sr * transport.bpm / 60;
        juce::Thread::sleep (block * 1000 / (int) sr); // real time, so the workers keep up
    }
    // .cue: a note pressed exactly on a downbeat plays that downbeat's event (not just the next bar's)
    {
        juce::String err;
        transport.ppq = 0;
        auto p = fmt.createInstanceFromDescription (*descs[0], sr, block, err);
        p->setPlayHead (&transport);
        p->prepareToPlay (sr, block);
        setCode (*p, "$: note(\"c4\").s(\"sine\").cue(\"c3\", \"hold\")");
        float before = 0, after = 0;
        bool pressed = false;
        for (int b = 0; b < (int) (5 * sr / block); ++b) // press at bar 2 (4 s), listen for 0.5 s
        {
            buf.clear();
            midi.clear();
            const bool press = ! pressed && transport.ppq >= 8 - 1e-9;
            if (press) midi.addEvent (juce::MidiMessage::noteOn (1, 48, (juce::uint8) 100), 0), pressed = true;
            p->processBlock (buf, midi);
            (pressed ? after : before) = std::max (pressed ? after : before, buf.getMagnitude (0, block));
            transport.ppq += block / sr * transport.bpm / 60;
            juce::Thread::sleep (block * 1000 / (int) sr);
            if (pressed && transport.ppq > 9) break; // 0.5 s after the press, before bar 3
        }
        p->releaseResources();
        std::printf ("cue: peak %.3f before the press, %.3f in the 0.5 s after it\n", before, after);
        if (before > 0.01f || after < 0.01f) { std::printf ("host_test FAILED\n"); return 1; }
    }

    bool ok = true;
    for (int i = 0; i < count; ++i)
    {
        std::printf ("peak %.3f energy %8.3f  %s\n", peak[(size_t) i], energy[(size_t) i], codes[i].replace ("\n", " | ").toRawUTF8());
        ok &= peak[(size_t) i] > 0.01f;
    }
    // two $: patterns should sound like both alone together (the stack() version is the reference)
    ok &= energy[2] > 0.8 * (energy[0] + energy[1]);
    for (auto* p : plugins) p->releaseResources();
    plugins.clear();
    std::printf (ok ? "host_test OK\n" : "host_test FAILED\n");
    return ok ? 0 : 1;
}
