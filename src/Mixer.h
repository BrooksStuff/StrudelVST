#pragma once
// Audio-thread side of superdough: active voices, orbits (superdoughoutput.mjs: delay, reverb, djf,
// ducking), buses and analysers. Voices arrive fully built from the worker; nothing here allocates
// after prepare().
#include "Voice.h"
#include <juce_dsp/juce_dsp.h>
#include <mutex>

namespace sd
{
constexpr int kNumOrbits = 16, kMaxVoices = 256, kNumAnalysers = 8, kScopeSize = 2048;

// reverbGen.mjs: decaying noise, fade-in, lowpass sweeping lp -> dim. Runs on the worker.
inline juce::AudioBuffer<float> generateReverb (double sr, double decay, double fadeIn, double lpStart, double lpEnd, Rng& rng)
{
    const int frames = (int) std::round (decay * 1.5 * sr), decayFrames = std::max (1, (int) std::round (decay * sr));
    const int fadeFrames = (int) std::round (fadeIn * sr);
    const double base = std::pow (1.0 / 1000, 1.0 / decayFrames);
    juce::AudioBuffer<float> ir (2, std::max (1, frames));
    Ctx ctx { sr, 1 / sr };
    for (int c = 0; c < 2; ++c)
    {
        auto* d = ir.getWritePointer (c);
        double g = 1;
        for (int j = 0; j < frames; ++j, g *= base) d[j] = (float) ((rng.next() * 2 - 1) * g);
        for (int j = 0; j < fadeFrames && j < frames; ++j) d[j] *= (float) j / (float) fadeFrames;
    }
    if (lpStart > 0)
    {
        Biquad lp (Biquad::Lowpass, ctx);
        lp.Q.value = 0.0001;
        lp.frequency.setValueAtTime (std::min (lpStart, sr / 2), 0);
        lp.frequency.linearRampToValueAtTime (std::min (lpEnd, sr / 2), decay);
        float* l = ir.getWritePointer (0);
        float* r = ir.getWritePointer (1);
        for (int i = 0; i < frames; i += kBlock) lp.process (l + i, r + i, std::min (kBlock, frames - i), i / sr);
    }
    // ConvolverNode normalisation (Chrome): 1/rms * -58 dB calibration * 44.1k/sr
    double power = 0;
    for (int c = 0; c < 2; ++c)
        for (int j = 0; j < ir.getNumSamples(); ++j) power += (double) ir.getSample (c, j) * ir.getSample (c, j);
    power = std::max (std::sqrt (power / (2.0 * ir.getNumSamples())), 0.000125);
    ir.applyGain ((float) (1 / power * 0.00125 * 44100 / sr));
    return ir;
}

struct Orbit
{
    // inputs for the current sub-block
    float sumL[kBlock], sumR[kBlock], delL[kBlock], delR[kBlock], revL[kBlock], revR[kBlock];
    bool hasDelay = false, hasReverb = false, hasDjf = false;

    std::vector<float> line[2];
    size_t w = 0;
    double delayTime = 0, feedback = 0.5;

    std::unique_ptr<juce::dsp::Convolution> reverb;

    double djf = 0.5;
    double s0[2] {}, s1[2] {};

    double duckGain = 1, duckFrom = 1, duckTo = 1, duckT = 0, duckOnset = 0, duckAttack = 0;
    bool ducking = false;

    void clear()
    {
        std::fill (std::begin (sumL), std::end (sumL), 0.0f); std::fill (std::begin (sumR), std::end (sumR), 0.0f);
        std::fill (std::begin (delL), std::end (delL), 0.0f); std::fill (std::begin (delR), std::end (delR), 0.0f);
        std::fill (std::begin (revL), std::end (revL), 0.0f); std::fill (std::begin (revR), std::end (revR), 0.0f);
    }

    void process (float* outL, float* outR, int n, double sr)
    {
        if (hasDelay)
        {
            const size_t len = line[0].size(), d = (size_t) std::clamp (delayTime * sr, 1.0, (double) len - 1);
            for (int i = 0; i < n; ++i)
            {
                const size_t r = (w + len - d) % len;
                for (int c = 0; c < 2; ++c)
                {
                    const float del = line[c][r];
                    line[c][w] = (c ? delR : delL)[i] + del * (float) feedback;
                    (c ? sumR : sumL)[i] += del;
                }
                w = (w + 1) % len;
            }
        }
        if (hasReverb && reverb)
        {
            float* ch[] = { revL, revR };
            juce::dsp::AudioBlock<float> block (ch, 2, (size_t) n);
            reverb->process (juce::dsp::ProcessContextReplacing<float> (block));
            for (int i = 0; i < n; ++i) { sumL[i] += revL[i]; sumR[i] += revR[i]; }
        }
        if (hasDjf) // djf-processor: two TwoPoleFilters
        {
            const double value = clamp (djf, 0, 1);
            const int type = value > 0.51 ? 2 : value < 0.49 ? 1 : 0;
            const double v = type == 2 ? (value - 0.5) * 2 : type == 1 ? value * 2 : 1;
            const double cutoff = clamp (std::pow (v * 11, 4), 0, sr / 2 - 1);
            const double c = clamp (2 * std::sin (cutoff * PI / sr), 0, 1.14), rr = std::pow (0.5, 8 * 0.1 + 1), mrc = 1 - rr * c;
            if (type != 0)
                for (int ch = 0; ch < 2; ++ch)
                {
                    float* io = ch ? sumR : sumL;
                    for (int i = 0; i < n; ++i)
                    {
                        s0[ch] = mrc * s0[ch] - c * s1[ch] + c * io[i];
                        s1[ch] = mrc * s1[ch] + c * s0[ch];
                        io[i] = (float) (type == 1 ? s1[ch] : io[i] - s1[ch]);
                    }
                }
        }
        for (int i = 0; i < n; ++i)
        {
            if (ducking) // exponential ramp to ducked value over onset, then back to 1 over attack
            {
                duckT += 1 / sr;
                if (duckT < duckOnset) duckGain = duckFrom * std::pow (duckTo / duckFrom, duckT / std::max (duckOnset, 1e-9));
                else if (duckT < duckOnset + duckAttack) duckGain = duckTo * std::pow (1 / duckTo, (duckT - duckOnset) / duckAttack);
                else { duckGain = 1; ducking = false; }
            }
            outL[i] += sumL[i] * (float) duckGain;
            outR[i] += sumR[i] * (float) duckGain;
        }
    }

    void duck (double onset, double attack, double depth)
    {
        duckFrom = std::max (duckGain, 0.01);
        duckTo = clamp (1 - std::sqrt (depth), 0.01, duckFrom);
        duckOnset = onset; duckAttack = attack; duckT = 0; ducking = true;
    }
};

struct ScopeRing
{
    std::array<float, kScopeSize> data {};
    std::atomic<int> write { 0 };
    std::atomic<bool> used { false };
    void push (const float* l, const float* r, int n)
    {
        int w = write.load (std::memory_order_relaxed);
        for (int i = 0; i < n; ++i) { data[(size_t) w] = 0.5f * (l[i] + r[i]); w = (w + 1) % kScopeSize; }
        write.store (w, std::memory_order_release);
        used = true;
    }
};

class Mixer
{
public:
    struct Pending { int64_t startSample; std::unique_ptr<Voice> voice; };

    void prepare (double sampleRate, juce::dsp::ConvolutionMessageQueue& queue)
    {
        sr = sampleRate;
        for (auto& o : orbits)
        {
            o.line[0].assign ((size_t) (sr * 10), 0);
            o.line[1].assign ((size_t) (sr * 10), 0);
            o.reverb = std::make_unique<juce::dsp::Convolution> (juce::dsp::Convolution::NonUniform { 512 }, queue);
            o.reverb->prepare ({ sr, (juce::uint32) kBlock, 2 });
        }
        active.reserve (kMaxVoices);
        dead.reserve (kMaxVoices * 4);
        cutGroups.fill (nullptr);
    }

    Orbit& orbit (int n) { return orbits[(size_t) mod (n, kNumOrbits)]; }
    Bus* buses() { return busRead.data(); }
    ScopeRing& scope (int id) { return scopes[(size_t) mod (id - 1, kNumAnalysers)]; }

    // Renders [0, n) of the host block; pending voices start at their sample within it.
    void render (float* outL, float* outR, int n, int64_t blockStart, std::vector<Pending>& starts, int maxPolyphony)
    {
        size_t next = 0;
        for (int pos = 0; pos < n; pos += kBlock)
        {
            const int len = std::min (kBlock, n - pos);
            for (auto& o : orbits) o.clear();
            for (auto& b : busWrite) { std::fill (std::begin (b.L), std::end (b.L), 0.0f); std::fill (std::begin (b.R), std::end (b.R), 0.0f); }

            // start voices that begin inside this sub-block
            while (next < starts.size() && starts[next].startSample < blockStart + pos + len)
            {
                auto& p = starts[next++];
                const int offset = (int) std::max<int64_t> (0, p.startSample - (blockStart + pos));
                activate (std::move (p.voice), offset, maxPolyphony);
            }

            for (auto& acc : scopeAcc) { std::fill (std::begin (acc.L), std::end (acc.L), 0.0f); std::fill (std::begin (acc.R), std::end (acc.R), 0.0f); }
            scopeUsed.fill (false);
            for (auto& a : active)
            {
                if (! a.voice || a.voice->done()) continue;
                float l[kBlock] {}, r[kBlock] {};
                const int off = a.offset;
                a.voice->render (l + off, r + off, len - off);
                a.offset = 0;
                route (*a.voice, l, r, len);
            }
            for (int o = 0; o < kNumOrbits; ++o)
                if (orbitUsed[(size_t) o]) orbits[(size_t) o].process (outL + pos, outR + pos, len, sr);
            for (size_t k = 0; k < scopes.size(); ++k)
                if (scopeUsed[k]) scopes[k].push (scopeAcc[k].L, scopeAcc[k].R, len);
            std::swap (busRead, busWrite);
        }
        // finished voices go to `dead`, which the worker frees (no deallocation on the audio thread)
        if (std::unique_lock lock (deadLock, std::try_to_lock); lock.owns_lock())
            for (auto& a : active)
                if (a.voice && a.voice->done() && dead.size() < dead.capacity())
                {
                    for (auto& c : cutGroups) if (c == a.voice.get()) c = nullptr;
                    dead.push_back (std::move (a.voice));
                }
        active.erase (std::remove_if (active.begin(), active.end(), [] (auto& a) { return ! a.voice; }), active.end());
    }

    void allOff()
    {
        for (auto& a : active) if (a.voice) { a.voice->fadeStep = 1.0f / 64; }
    }

    void fadePreviews()
    {
        for (auto& a : active) if (a.voice && a.voice->preview) a.voice->fadeStep = 1.0f / 64; // 64 samples: instant, no click (as allOff)
    }

    // Worker side: frees finished voices outside the audio thread.
    void freeDead()
    {
        std::lock_guard lock (deadLock);
        dead.clear();
    }

private:
    struct Active { std::unique_ptr<Voice> voice; int offset = 0; };

    void activate (std::unique_ptr<Voice> v, int offset, int maxPolyphony)
    {
        if (! v) return;
        int live = 0;
        for (auto& a : active) if (a.voice && a.voice->fadeStep == 0) ++live;
        for (auto& a : active) // superdough: oldest voices fade out over 0.25 s past maxPolyphony
        {
            if (live < maxPolyphony) break;
            if (a.voice && a.voice->fadeStep == 0) { a.voice->fadeStep = (float) (1 / (0.25 * sr)); --live; }
        }
        if (v->cut >= 0)
        {
            auto& prev = cutGroups[(size_t) mod (v->cut, (double) cutGroups.size())];
            if (prev && prev->fadeStep == 0) prev->fadeStep = (float) (1 / (0.01 * sr));
            prev = v.get();
        }
        auto& o = orbit (v->orbit);
        orbitUsed[(size_t) mod (v->orbit, kNumOrbits)] = true;
        if (v->delay > 0 && v->delaytime > 0 && v->delayfeedback > 0) { o.hasDelay = true; o.delayTime = v->delaytime; o.feedback = v->delayfeedback; }
        if (v->room > 0) o.hasReverb = true;
        if (v->djf >= 0) { o.hasDjf = true; o.djf = v->djf; }
        for (auto& d : v->ducks) orbit (d.orbit).duck (d.onset, d.attack, d.depth);
        if (active.size() < (size_t) kMaxVoices) active.push_back ({ std::move (v), offset });
        else if (std::unique_lock lock (deadLock, std::try_to_lock); lock.owns_lock() && dead.size() < dead.capacity()) dead.push_back (std::move (v));
        // ponytail: past kMaxVoices live voices the new one is freed here, on the audio thread; maxPolyphony fades keep this rare
    }

    void route (const Voice& v, const float* l, const float* r, int n)
    {
        auto& o = orbit (v.orbit);
        const float dry = v.dry >= 0 ? (float) v.dry : 1.0f;
        for (int i = 0; i < n; ++i) { o.sumL[i] += l[i] * dry; o.sumR[i] += r[i] * dry; }
        if (v.delay > 0 && v.delaytime > 0 && v.delayfeedback > 0)
            for (int i = 0; i < n; ++i) { o.delL[i] += l[i] * (float) v.delay; o.delR[i] += r[i] * (float) v.delay; }
        if (v.room > 0)
            for (int i = 0; i < n; ++i) { o.revL[i] += l[i] * (float) v.room; o.revR[i] += r[i] * (float) v.room; }
        if (v.bus >= 0)
        {
            auto& b = busWrite[(size_t) v.bus];
            for (int i = 0; i < n; ++i) { b.L[i] += l[i] * (float) v.busgain; b.R[i] += r[i] * (float) v.busgain; }
        }
        if (v.analyze > 0)
        {
            const auto k = (size_t) mod (v.analyze - 1, kNumAnalysers);
            scopeUsed[k] = true;
            for (int i = 0; i < n; ++i) { scopeAcc[k].L[i] += l[i]; scopeAcc[k].R[i] += r[i]; }
        }
    }

    double sr = 48000;
    std::array<Orbit, kNumOrbits> orbits;
    std::array<bool, kNumOrbits> orbitUsed {};
    std::array<Bus, kNumBuses> busA, busB;
    std::array<Bus, kNumBuses>& busRead = busA;
    std::array<Bus, kNumBuses>& busWrite = busB;
    std::array<ScopeRing, kNumAnalysers> scopes;
    std::vector<Active> active;
    std::vector<std::unique_ptr<Voice>> dead;
    std::mutex deadLock;
    std::array<Bus, kNumAnalysers> scopeAcc;
    std::array<bool, kNumAnalysers> scopeUsed {};
    std::array<Voice*, 64> cutGroups;
};
} // namespace sd
