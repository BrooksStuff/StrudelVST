// End-to-end check of the engine path the plugin uses: Strudel code -> QuickJS query -> JSON events ->
// sd::buildVoice -> sd::Mixer. Renders each sound source/effect and checks the output is finite and audible.
#include "StrudelEngine.h"
#include "Mixer.h"
#include "BinaryData.h"
#include <chrono>
#include <cstdio>

#define CHECK(x) if (! (x)) { std::printf ("FAIL line %d: %s\n", __LINE__, #x); return 1; }

static constexpr double sr = 48000, cps = 0.5;

struct Rig
{
    StrudelEngine engine { BinaryData::strudel_bundle_js, (size_t) BinaryData::strudel_bundle_jsSize };
    SampleLibrary samples;
    sd::Mixer mixer;
    juce::dsp::ConvolutionMessageQueue queue;
    std::map<std::string, std::shared_ptr<const std::vector<float>>> noise;
    sd::Rng rng;
    std::string lastError;

    Rig() { mixer.prepare (sr, queue); }

    juce::var query (double b, double e, bool midi = false)
    {
        return juce::JSON::parse (juce::String (engine.query (b, e, cps, sr, midi)));
    }

    // Renders `seconds` of the current pattern from cycle 0; returns the peak level (-1 if non-finite).
    float render (double seconds)
    {
        std::vector<sd::Mixer::Pending> starts;
        auto events = query (0, seconds * cps);
        std::map<int, std::vector<float>> pcm;
        for (int i = 0; i < events.size(); ++i)
            if (events[i].hasProperty ("p")) pcm[(int) events[i]["p"]] = engine.pcm ((int) events[i]["p"]);
        for (int i = 0; i < events.size(); ++i)
        {
            auto& e = events[i];
            if (! e.hasProperty ("v")) continue;
            sd::BuildEnv env;
            env.ctx = { sr, 1 / sr };
            env.cps = cps;
            env.cycle = e["b"];
            env.samples = &samples;
            env.buses = mixer.buses();
            env.noiseCache = &noise;
            env.rng = &rng;
            if (e.hasProperty ("p")) env.pcm = &pcm[(int) e["p"]];
            std::string err;
            auto v = sd::buildVoice (e["v"], (double) e["d"] / cps, env, err);
            if (! err.empty()) lastError = err;
            if (v && v->room > 0)
                mixer.orbit (v->orbit).reverb->loadImpulseResponse (sd::generateReverb (sr, 2, 0.1, 15000, 1000, rng), sr,
                                                                    juce::dsp::Convolution::Stereo::yes, juce::dsp::Convolution::Trim::no,
                                                                    juce::dsp::Convolution::Normalise::no);
            if (v) starts.push_back ({ (int64_t) ((double) e["b"] / cps * sr), std::move (v) });
        }
        if (starts.empty()) return 0;
        juce::Thread::sleep (50); // let the convolution's background loader swap the IR in
        const int total = (int) (seconds * sr), block = 512;
        std::vector<float> L (block), R (block);
        float peak = 0;
        size_t next = 0;
        std::vector<sd::Mixer::Pending> due;
        for (int pos = 0; pos < total; pos += block)
        {
            due.clear();
            while (next < starts.size() && starts[next].startSample < pos + block) due.push_back (std::move (starts[next++]));
            std::fill (L.begin(), L.end(), 0.0f);
            std::fill (R.begin(), R.end(), 0.0f);
            mixer.render (L.data(), R.data(), block, pos, due, 128);
            for (int i = 0; i < block; ++i)
            {
                if (! std::isfinite (L[(size_t) i]) || ! std::isfinite (R[(size_t) i])) return -1;
                peak = std::max ({ peak, std::abs (L[(size_t) i]), std::abs (R[(size_t) i]) });
            }
        }
        mixer.allOff();
        due.clear();
        for (int i = 0; i < 20; ++i) mixer.render (L.data(), R.data(), block, total + i * block, due, 128); // fade out
        mixer.freeDead();
        return peak;
    }
};

static bool writeWav (const juce::File& f, double freq, int frames)
{
    f.getParentDirectory().createDirectory();
    juce::AudioBuffer<float> b (1, frames);
    for (int i = 0; i < frames; ++i) b.setSample (0, i, (float) (0.5 * std::sin (2 * juce::MathConstants<double>::pi * freq * i / 44100)));
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> out (f.createOutputStream().release());
    if (! out) return false;
    std::unique_ptr<juce::AudioFormatWriter> writer (wav.createWriterFor (out.get(), 44100, 1, 16, {}, 0));
    if (! writer) return false;
    out.release(); // the writer owns the stream now
    return writer->writeFromAudioSampleBuffer (b, 0, frames);
}

int main()
{

    Rig rig;

    // a sample folder like the user's: sounds = folder names, n = file order
    auto root = juce::File::getSpecialLocation (juce::File::tempDirectory).getChildFile ("strudelvst_test_samples");
    root.deleteRecursively();
    CHECK (writeWav (root.getChildFile ("bd/0.wav"), 60, 8000));
    CHECK (writeWav (root.getChildFile ("bd/1.wav"), 90, 8000));
    CHECK (writeWav (root.getChildFile ("wt_test/a.wav"), 44100.0 / 2048, 2048 * 4));
    CHECK (rig.samples.scan (root) == 2);

    const char* audible[] = {
        "note(\"c3 e3 g3\").s(\"sawtooth\")",
        "note(\"c3\").s(\"square\").lpf(400).lpenv(4).lpq(5)",
        "note(\"c3\").s(\"triangle\").hpf(300).bpf(800)",
        "note(\"c3\").s(\"sine\").fm(4).fmh(1.5).fmattack(0.1)",
        "note(\"c3\").s(\"supersaw\").unison(7).detune(0.3)",
        "note(\"c3\").s(\"pulse\").pw(0.2).pwrate(4)",
        "note(\"c3\").s(\"sbd\")",
        "s(\"white pink brown\")",
        "s(\"crackle\").density(0.5)",
        "note(\"c2\").s(\"saw\").vowel(\"a\")",
        "note(\"c3\").s(\"saw\").distort(\"2:0.8:fold\").shape(0.5).crush(4).coarse(4)",
        "note(\"c3\").s(\"saw\").phaser(2).tremolo(4)",
        "note(\"c3\").s(\"saw\").delay(0.5).room(0.5)",
        "note(\"c3\").s(\"saw\").vib(5).vibmod(0.5).penv(12)",
        "note(\"c3\").s(\"saw\").lpf(500).lfo({ c: \"cutoff\", r: 4, depth: 0.5 })",
        "note(\"c3\").s(\"saw\").compressor(-20).pan(0.2).djf(0.3)",
        "note(\"c3\").s(\"saw\").ftype(\"ladder\").lpf(600)",
        "s(\"bytebeat:3\")",
        "s(\"z_sine\")",
        "s(\"bd:1\").speed(-1)",
        "s(\"bd\").begin(0.2).end(0.8).loop(1)",
        "note(\"c3\").s(\"wt_test\").wt(0.5).warp(0.3).warpmode(\"fold\")",
        "note(\"c3\").s(\"sawtooth\").partials([1, 0.5, 0.25])",
        "note(\"c3\").s(\"saw\").stretch(0.5)",
        "note(\"c3\").s(\"saw\").transient(0.5)",
        "stack(note(\"c3\").s(\"saw\").bus(1).dry(0), s(\"bus:1\").gain(1))",
    };
    for (auto* code : audible)
    {
        rig.lastError.clear();
        auto err = rig.engine.evaluate (code);
        const float peak = err.empty() ? rig.render (1.0) : 0;
        std::printf ("%-75s peak %.3f %s%s\n", code, peak, err.c_str(), rig.lastError.c_str());
        CHECK (err.empty());
        CHECK (peak > 0.001f && peak < 8);
    }

    CHECK (rig.engine.evaluate ("s(\"nosuchsound\")").empty());
    rig.lastError.clear();
    rig.render (0.5);
    CHECK (rig.lastError.find ("not found") != std::string::npos);

    // MIDI and OSC events
    CHECK (rig.engine.evaluate ("note(\"c3 e3\").ccn(74).ccv(0.5).midibend(0.5)").empty());
    auto ev = rig.query (0, 1, true);
    CHECK (ev.size() == 2 && (int) ev[0]["m"]["note"] == 48 && ev[0]["m"]["ccs"].size() == 1);
    CHECK (rig.engine.evaluate ("stack(note(\"c3\").midi(3), note(\"e3\").midi(), note(\"g3\").s(\"saw\"))").empty());
    ev = rig.query (0, 1);
    CHECK (ev.size() == 3);
    for (auto& e : *ev.getArray())
        if (e.hasProperty ("m")) CHECK ((int) e["m"]["port"] == ((int) e["m"]["note"] == 48 ? 3 : 1));
        CHECK (rig.engine.evaluate ("s(\"bd\").osc()").empty());
    ev = rig.query (0, 1);
    CHECK (ev.size() == 1 && ev[0]["o"]["s"].toString() == "bd");

    // syntax errors keep the previous pattern
    CHECK (! rig.engine.evaluate ("note(\"c3\".oops").empty());
    CHECK (rig.query (0, 1).size() == 1);

    // the worker queries 1/16-cycle chunks; each must be far cheaper than the 125 ms it covers at 120 BPM
    CHECK (rig.engine.evaluate ("$: s(\"bd*4, [- sd]*2, hh*16\")\n$: note(\"<c2 eb2 g1 bb1>*8\").s(\"sawtooth\").lpf(800)").empty());
    auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 160; ++i) rig.engine.query (i / 16.0, (i + 1) / 16.0, cps, sr, false);
    auto us = std::chrono::duration<double, std::micro> (std::chrono::steady_clock::now() - t0).count() / 160;
    std::printf ("query: %.0f us per 1/16-cycle chunk\n", us);
    CHECK (us < 20000);

    root.deleteRecursively();
    std::puts ("engine_test OK");
    return 0;
}
